"""Exact, guarded substitutions for the two private demand variants."""
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parents[3]
HOST_SOURCE = "Source/Runtime/Render/Private/RayTracing/DiffuseGI.cpp"
SHADER_SOURCE = "RayTracing/RayTracedDiffuseGI.hlsl"


def replace(source, anchor, replacement):
    if source.count(anchor) != 1:
        raise ValueError(f"Ambiguous or missing demand overlay anchor: {anchor[:100]!r}")
    return source.replace(anchor, replacement)


def host_transform(path, source):
    if path != ROOT / HOST_SOURCE:
        raise ValueError(f"Unexpected demand host translation unit: {path}")
    anchor = '#include "Resources/RenderSubmissionTracker.h"'
    source = replace(source, anchor, anchor+'\n#include "SurfaceDemandReadback.h"')
    anchor = "        [[nodiscard]] uint64 CounterBytes() const noexcept"
    source = replace(source, anchor, "        SurfaceDemand::Capture surfaceDemand;\n\n" + anchor)
    anchor = "        [[nodiscard]] uint64 CounterBytes() const noexcept\n        {"
    source = replace(source, anchor, anchor+"""
            return surfaceDemand.Enabled() ? SurfaceDemand::Bytes : StandardCounterBytes();
        }

        [[nodiscard]] uint64 StandardCounterBytes() const noexcept
        {""")
    anchor = '        if (materials.empty() || materials.size()!=geometry.size()) return fail("GI material/geometry table mismatch");'
    source = replace(source, anchor, anchor+"""
        const uint64 tick = context.effectTime.simulationTick;
        if ((m_device->GetBackendType() != RHIBackendType::Vulkan &&
             m_device->GetBackendType() != RHIBackendType::DX12) ||
            context.pointBounceProbe || frame->pointLights.enabled || context.litReflections ||
            context.enableSplitPointLightGIHistory)
            return fail("Surface demand host admits only unlayered hardware environment GI");
        if (tick >= SurfaceDemand::FirstTick && tick <= SurfaceDemand::LastTick &&
            !frame->surfaceDemand.Prepare(context, *m_scene, *m_resources, geometry.size()))
            return fail("Surface demand scene, instance or texture evidence is unavailable");
""")
    anchor = """        constexpr PointBounce::Counters zero{};
        frame->zero = Upload(*m_device, zero.data(), frame->CounterBytes(), 0,
                             RHIBufferUsage::CopySrc, "GICounterZero");"""
    source = replace(source, anchor, """        constexpr PointBounce::Counters zero{};
        std::vector<uint8> demandZero(frame->surfaceDemand.Enabled() ? SurfaceDemand::Bytes : 0);
        if (frame->surfaceDemand.Enabled())
            std::memcpy(demandZero.data()+SurfaceDemand::Bytes-sizeof(uint32),
                        &frame->surfaceDemand.writeSamples, sizeof(uint32));
        frame->zero = Upload(*m_device, frame->surfaceDemand.Enabled() ?
                             static_cast<const void*>(demandZero.data()) : static_cast<const void*>(zero.data()),
                             frame->CounterBytes(), 0, RHIBufferUsage::CopySrc, "GICounterZero");""")
    anchor = '        desc.debugName="DiffuseGIPreExposedIrradiance";'
    source = replace(source, anchor, """        if (!frame->surfaceDemand.PrepareReadback(*m_device, graph))
            return fail("G4 irradiance control readback unavailable");
        if (frame->surfaceDemand.irradiance)
            desc.usage = desc.usage | RHITextureUsage::CopySrc;
""" + anchor)
    anchor = "            { d.frame=frame; b.Read(frame->counterHandle,RHIResourceState::CopySource); b.Write(frame->readbackHandle,RHIResourceState::CopyDest); },"
    source = replace(source, anchor, """            {
                d.frame = frame;
                b.Read(frame->counterHandle, RHIResourceState::CopySource);
                b.Write(frame->readbackHandle, RHIResourceState::CopyDest);
                if (frame->surfaceDemand.irradiance)
                {
                    b.Read(frame->output, RHIResourceState::CopySource);
                    b.Write(frame->surfaceDemand.irradianceHandle, RHIResourceState::CopyDest);
                }
            },""")
    anchor = "                d.frame->readbackRecorded = true;"
    source = replace(source, anchor, """                if (d.frame->surfaceDemand.irradiance)
                {
                    auto* image = c.GetTexture(d.frame->output);
                    auto* readback = c.GetBuffer(d.frame->surfaceDemand.irradianceHandle);
                    if (!image || !readback || readback != d.frame->surfaceDemand.irradiance.Get())
                    {
                        c.MarkExecutionFailed("GI linear control has no readback source or destination");
                        return;
                    }
                    RHIBufferTextureCopyDesc copy;
                    copy.bufferRowPitch = 2560 * 8;
                    copy.bufferImageHeight = 1440;
                    copy.textureRegion = {0, 0, 2560, 1440};
                    c.Commands().CopyTextureToBuffer(image, readback, copy);
                }
""" + anchor)
    anchor = "                std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->CounterBytes()));"
    return replace(source, anchor, """                std::memcpy(counts.data(), bytes, static_cast<size_t>(frame->StandardCounterBytes()));
                if (frame->surfaceDemand.Enabled() && !frame->surfaceDemand.Write(bytes, frame->completion))
                {
                    counts[1] = 1;
                    counts[4] |= 0x40000000u;
                }""")


def shader_transform(source):
    anchor = "bool GISample(uint index, RayTracingMaterialTextureSamplingMetadata sampling,\n" \
             "    RayTracingInstanceAlphaMetadata geometry, uint3 indices, float3 bary, out float4 value)\n{"
    source = replace(source, anchor,
                     '#include "SurfaceDemand.hlsl"\n\n' + anchor.replace("out float4 value)", "out float4 value, out SurfaceFootprint footprint)") +
                     "\n    footprint = (SurfaceFootprint)0;")
    anchor = "    float2 p = uv * float2(width,height);"
    source = replace(source, anchor, """    footprint.textureIndex = index;
    footprint.width = width;
    footprint.height = height;
    footprint.flags = sampling.SamplerFlags;
    footprint.uv = uv;
""" + anchor)
    anchor = """        value = GITextures[NonUniformResourceIndex(index)].Load(int3(
            GIWrap(q.x,width,cs,ms),GIWrap(q.y,height,ct,mt),0));"""
    source = replace(source, anchor, """        const int x = GIWrap(q.x,width,cs,ms);
        const int y = GIWrap(q.y,height,ct,mt);
        footprint.taps = uint4(x, x, y, y);
        value = GITextures[NonUniformResourceIndex(index)].Load(int3(x,y,0));""")
    anchor = "        const int y1 = GIWrap(q.y + 1, height, ct, mt);"
    source = replace(source, anchor, anchor+"""
        footprint.taps = uint4(x0,x1,y0,y1);
        footprint.fraction = f;""")
    anchor = "    return all(isfinite(value)) ? true : GIInvalid(8);"
    source = replace(source, anchor, "    footprint.value = value;\n" + anchor)
    anchor = "bool GIResolve(BuiltInTriangleIntersectionAttributes hit, out GIResolvedSurface surface, out float alpha)"
    source = replace(source, anchor, """bool GISample(uint index, RayTracingMaterialTextureSamplingMetadata sampling,
    RayTracingInstanceAlphaMetadata geometry, uint3 indices, float3 bary, out float4 value)
{
    SurfaceFootprint unused;
    return GISample(index, sampling, geometry, indices, bary, value, unused);
}

bool GIResolve(BuiltInTriangleIntersectionAttributes hit, out GIResolvedSurface surface, out float alpha, uint stage)""")
    anchor = "    float4 base = m.BaseColorFactor, sampled;"
    source = replace(source, anchor, anchor+"""
    SurfaceFootprint footprint = (SurfaceFootprint)0;
    footprint.textureIndex = 0xffffffffu;
    footprint.value = base;""")
    anchor = "GISample(m.BaseColorTextureTableIndex,m.BaseColorTextureSampling,g,indices,bary,sampled)"
    source = replace(source, anchor, anchor[:-1]+",footprint)")
    anchor = "    if (dot(normal,WorldRayDirection()) > 0) normal = -normal;"
    source = replace(source, anchor, "    const float3 surfaceDemandNormal = normal;\n" + anchor)
    anchor = "    if(!all(isfinite(normal))) return GIInvalidMaterial(2048,normal.x);"
    source = replace(source, anchor, anchor+"""
    if (stage == 2u && (m.Flags & RT_MATERIAL_ALPHA_TEST) != 0 && alpha < m.MaterialFactors.z)
        stage = 3u;
    SurfaceDemandRecord(stage, bary, surfaceDemandNormal, any(surface.transmission > 0), m.Flags, footprint);""")
    anchor = """    GIResolvedSurface surface; float alpha;
    if (!GIResolve(hit,surface,alpha))"""
    source = replace(source, anchor, anchor.replace("alpha))", "alpha,2u))"))
    anchor = """    float alpha; GIResolvedSurface surface;
    if (!GIResolve(hit,surface,alpha))"""
    source = replace(source, anchor, anchor.replace("alpha))", "alpha,1u))"))
    anchor = "    if (any(pixel>=GIExtentSamplesSeed.xy)) return;"
    return replace(source, anchor, anchor+"\n    if (all(pixel == 0)) SurfaceDemandHeader();")
