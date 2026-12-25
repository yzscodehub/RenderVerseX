"""Isolated RawDiffuse presentation experiment. No edits to the shipping shaders."""


def patch(source, replace_one):
    # Carry only the accepted irradiance replacement, never the G1 control.
    # Current alpha and history alpha are private to this RawDiffuse trial.
    composite = source / "RayTracing/DiffuseGIComposite.hlsl"
    text = replace_one(composite.read_text("utf8"), "    uint bytes;", """    float probeTag = scene.a;
    uint bytes;""")
    text = replace_one(text, "        Diagnostics.Store(66320u", """        const uint cell = local.y * 80u + local.x;
        const float4 hit = asfloat(Diagnostics.Load4(4880u + cell * 16u));
        if (DiagnosticView.x == 1 && Diagnostics.Load(236u) == 1u &&
            Diagnostics.Load(240u) == 1u && hit.x > 0 && hit.w >= 0 && isfinite(hit.w))
            probeTag = -1.0 - 16.0 * hit.w;
        Diagnostics.Store(66320u""")
    text = replace_one(text, "float4(color,scene.a)", "float4(color,probeTag)")
    composite.write_text(text, "utf8")

    taa = source / "PostProcess/TAA.hlsl"
    text = taa.read_text("utf-8-sig")
    from pathlib import Path
    include = Path(__file__).with_name("RoomTemporal.hlsli")
    with taa.with_name(include.name).open("xb") as out:
        out.write(include.read_bytes())
    text = replace_one(text, "struct CurrentColorNeighborhood",
                       '#include "RoomTemporal.hlsli"\n\nstruct CurrentColorNeighborhood')
    text = replace_one(text, "    float reactiveMaximum;",
                       "    RoomSupport room;\n    float reactiveMaximum;")
    text = replace_one(text, "    // Keep the traversal",
                       "    neighborhood.room = RoomBegin(centerPixel);\n    // Keep the traversal")
    text = replace_one(text, "            reconstructed += float4(sampleRGB, SanitizeScalar(rawSample.a)) * weight;",
                       """            const float alpha = RoomGather(neighborhood.room, samplePixel, int2(x,y),
                                           rawSample, sampleRGB, weight);
            reconstructed += float4(sampleRGB, alpha) * weight;""")
    text = replace_one(text, "    float stochasticCount = 1.0;", """    float3 displayAverage = 0;
    float displayWeight = 0;
    float stochasticCount = 1.0;""")
    text = replace_one(text, "        resolved = lerp(current, history, historyWeight);",
                       """        resolved = lerp(current, history, historyWeight);
        if (neighborhood.room.compatible && previousUVInBounds && depthMatches &&
            reactive == 0 && RVXExposureStateIsValid(exposureState))
        {
            RoomResolve(neighborhood.room, pixel, extent, previousUV, sceneVelocityUV,
                neighborhood.minimumYCoCg, neighborhood.maximumYCoCg, historyRescale,
                historyWeight, resolved, displayAverage, displayWeight);
        }""")
    text = replace_one(text, "        SanitizeColor(resolved),",
                       "        SanitizeColor(lerp(resolved, displayAverage, displayWeight)),")
    text = replace_one(text, "    output.HistoryColorCandidate = float4(historyCandidate,",
                       """    const bool tagged = neighborhood.room.compatible && reactive == 0;
    output.HistoryColorCandidate = float4(historyCandidate,""")
    text = replace_one(text, "ResolvePolicy.z > 0.5 ? stochasticCount : SanitizeScalar(currentSample.a)",
                       """ResolvePolicy.z > 0.5 ? stochasticCount :
            (tagged ? neighborhood.room.tag : SanitizeScalar(currentSample.a))""")
    taa.write_text(text, "utf8")
