"""Inline the private G5 continuation estimator in the layered ray library."""
from pathlib import Path

GRID = Path(__file__).with_name("Grid.hlsli")


def shader(source: str) -> str:
    def replace(old, new):
        nonlocal source
        if source.count(old) != 1:
            raise ValueError(f"Expected one G5 shader anchor: {old}")
        source = source.replace(old, new)

    def after(anchor, body):
        replace(anchor, anchor + "\n#if RVX_GI_SEPARATE_POINT\n" + body + "\n#endif")

    if "G5Context" in source:
        raise ValueError("G5 shader already instrumented")
    grid = GRID.read_text(encoding="utf8")
    if "#include" in grid or "register(" in grid:
        raise ValueError("Grid must use existing bindings and headers")
    anchor = "float3 GITraceIncident(float3 position, float3 direction, uint sequenceIndex, uint seed,"
    replace(anchor, grid + "\n" + anchor + """
#if RVX_GI_SEPARATE_POINT
    inout G5Context grid,
#endif""")
    for invocation in ("origin,direction,sequenceIndex,seed", "origin, direction, sequenceIndex, seed",
                       "origin,direction,index,seed"):
        after("GITraceIncident(" + invocation + ",", "            grid,")
    after("    float3 pointSum=0;", """    G5Context grid = (G5Context)0;
    if (!G5Initialize(pixel, grid))
    {
        if (all(pixel == 0u))
        {
            GIInvalid(0x100000u);
            GIDiagnostics.InterlockedAdd(4u, 1u);
        }
        GIOutput[pixel] = float4(0, 0, 0, -1);
        return;
    }""")
    after("        pointLightSamples.incident = 0;", """        // Independent pixel/frame/sample hash, never a Sobol low-bit test.
        grid.refresh = (GIHash(grid.salt ^ seed ^ GIHash(sampleIndex ^ 0x7591bcb5u)) & 3u) == 0u ? 1u : 0u;""")
    after("    uint diffuseBounces=0; bool terminated=false;", "    G5Path tail = (G5Path)0;")
    env = "GIEnvironment.SampleLevel(GIEnvironmentSampler,direction,0).rgb"
    replace("            radiance+=throughput*"+env+"*GIEnvironmentAndBias.x;",
            "            const float3 environment = "+env+""";
            radiance+=throughput*environment*GIEnvironmentAndBias.x;
#if RVX_GI_SEPARATE_POINT
            if (tail.key != 0u) tail.incoming += tail.weight * environment * GIEnvironmentAndBias.x;
#endif""")
    after("        radiance+=throughput*hit.emission;",
          "        if (tail.key != 0u) tail.incoming += tail.weight * hit.emission;")
    after("            throughput*=hit.transport;\n            position=hit.position+direction*GIEnvironmentAndBias.y;",
          "            if (tail.key != 0u) tail.weight *= hit.transport;")
    after("""        if(diffuseBounces>=2u) { terminated=true; break; }
        throughput*=hit.transport;""", """        // Point visibility and first-hit emission are complete. Keep the
        // original estimator untouched on refresh, with an independent tail
        // starting at unit throughput (no subtracting or dividing prefix RGB).
        if (tail.key != 0u)
        {
            tail.weight *= hit.transport;
            if (all(throughput == 0) && any(tail.weight > 0))
            {
                // Channel masking stopped this path before the tail was complete.
                ++grid.rejected;
                tail.key = 0u;
            }
        }
        if (grid.mode != 0u && pointLightsEnabled && diffuseBounces == 0u &&
            any(throughput > 0.0))
        {
            ++grid.eligible;
            if (!RVX_IsDiffuseGIRadiance(throughput) || !all(isfinite(hit.position)) ||
                !all(isfinite(hit.normal)) || !(dot(hit.normal, hit.normal) > 0.0))
            {
                ++grid.invalid;
                valid = GIInvalid(0x100000u);
                break;
            }
            tail.key = G5Key(hit.position, hit.normal);
            if (tail.key == 0u || segment + 1u >= 32u)
            {
                tail.key = 0u;
                ++grid.rejected;
            }
            else
            {
                float3 cached;
                if (G5Probe(tail.key, grid, valid, cached))
                {
                    radiance += throughput * cached;
                    ++grid.hits;
                    tail.key = 0u;
                    terminated = true;
                    break;
                }
                if (!valid) break;
                tail.weight = 1.0;
            }
        }""")
    after("        throughput *= weight;", """        if (tail.key != 0u)
        {
            if (!isfinite(weight) || weight <= 0.0)
            {
                ++grid.rejected;
                tail.key = 0u;
            }
            else tail.weight *= weight;
        }""")
    after("    valid=valid && terminated && RVX_IsDiffuseGIRadiance(radiance);",
          "    if (tail.key != 0u) G5Finish(tail, grid, valid);")
    after("    uint reflectedRays=WaveActiveSum(reflectionRays);",
          "    if (grid.mode != 0u) G5Report(grid);")
    return source
