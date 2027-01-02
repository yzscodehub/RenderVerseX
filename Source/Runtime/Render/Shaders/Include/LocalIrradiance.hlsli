#ifndef RVX_LOCAL_IRRADIANCE_HLSLI
#define RVX_LOCAL_IRRADIANCE_HLSLI

// The offline atlas contains six signed-axis irradiances, not radiances.
// Evaluate only the three faces selected by the surface normal. The squared
// weights sum to one, including when every face sees a uniform environment.
float3 RVX_LocalIrradiance(Texture2D<float4> atlas, float3 position, float3 normal,
                           float3 reflection, float3 environmentIrradiance,
                           out float reflectedSkyVisibility)
{
    reflectedSkyVisibility = 1.0;
    const int3 count = int3(atlas.Load(int3(0, 0, 0)).xyz);
    const float3 origin = atlas.Load(int3(1, 0, 0)).xyz;
    const float3 spacing = atlas.Load(int3(2, 0, 0)).xyz;
    const float3 field = (position - origin) / spacing;
    const float3 outside = max(-field, field - float3(count - 1));
    const float fade = smoothstep(0.6, 1.5, max(outside.x, max(outside.y, outside.z)));
    if (fade >= 1.0)
        return environmentIrradiance;

    const float3 samplePosition = position + normal * (0.12 * min(spacing.x, min(spacing.y, spacing.z)));
    const float3 voxel = clamp((samplePosition - origin) / spacing, 0.0, float3(count - 1));
    const int3 base = min(int3(floor(voxel)), count - 2);
    const float3 t = voxel - float3(base);
    const int3 faces = int3(normal.x < 0.0 ? 1 : 0, normal.y < 0.0 ? 3 : 2, normal.z < 0.0 ? 5 : 4);
    const float3 axes = normal * normal;
    const float3 reflectionAxes = reflection * reflection;
    float3 sum = 0.0;
    float skyWeight = 0.0;
    float total = 0.0;
    [loop] for (int i = 0; i != 8; ++i)
    {
        const int3 side = int3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        const int3 cell = base + side;
        const float3 blend = lerp(1.0 - t, t, float3(side));
        const float trilinear = blend.x * blend.y * blend.z;
        if (trilinear <= 0.0)
            continue;
        const int3 address = int3(cell.x * 8, 1 + cell.y + cell.z * count.y, 0);
        const float4 tail = atlas.Load(address + int3(7, 0, 0));
        if (tail.z < 0.5)
            continue;

        // Moments in the cone pointing from the probe to the surface suppress
        // contributions from the far side of a nearby wall or piece of furniture.
        const float3 delta = samplePosition - (origin + spacing * float3(cell));
        const float distanceToSample = max(length(delta), 0.0001);
        const float3 direction = delta / distanceToSample;
        const float3 magnitude = abs(direction);
        const int axis = magnitude.x > max(magnitude.y, magnitude.z) ? 0 :
                         (magnitude.y > magnitude.z ? 1 : 2);
        const int cone = 2 * axis + (direction[axis] < 0.0 ? 1 : 0);
        const float mean = atlas.Load(address + int3(cone, 0, 0)).a;
        const float4 moments = atlas.Load(address + int3(6, 0, 0));
        const float second = cone < 4 ? moments[cone & 3] : tail[cone & 1];
        const float variance = max(second - mean * mean, 0.0001);
        const float behind = max(distanceToSample - mean, 0.0);
        const float visibility = variance / (variance + behind * behind);
        const float facing = saturate(0.5 - 0.5 * dot(normal, direction));
        const float weight = trilinear * (0.05 + facing * facing) *
                             visibility * visibility * visibility;
        const float3 irradiance =
            axes.x * atlas.Load(address + int3(faces.x, 0, 0)).rgb +
            axes.y * atlas.Load(address + int3(faces.y, 0, 0)).rgb +
            axes.z * atlas.Load(address + int3(faces.z, 0, 0)).rgb;
        sum += weight * irradiance;
        // Rays escaping the room reach the 32 m bake limit. E[d^2] / 32^2
        // bounds the open fraction of a cone without a binary wall test.
        const float3 reflectedMoments = float3(
            reflection.x < 0.0 ? moments.y : moments.x,
            reflection.y < 0.0 ? moments.w : moments.z,
            reflection.z < 0.0 ? tail.y : tail.x);
        skyWeight += weight * dot(reflectedMoments, reflectionAxes) / (32.0 * 32.0);
        total += weight;
    }
    if (total <= 1.0e-7)
        return environmentIrradiance;
    reflectedSkyVisibility = lerp(saturate(skyWeight / total), 1.0, fade);
    return lerp(sum / total, environmentIrradiance, fade);
}

#endif
