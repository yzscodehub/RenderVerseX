#ifndef RVX_CLEARCOAT_TRANSPORT_HLSLI
#define RVX_CLEARCOAT_TRANSPORT_HLSLI

// Single-scatter dielectric coat. The caller samples this lobe separately
// from diffuse and averages over every proposal, including rejected ones.
float RVX_ClearcoatSmithG1(float cosine, float alpha2)
{
    return 2.0 * cosine / (cosine + sqrt(alpha2 + (1.0 - alpha2) * cosine * cosine));
}

float3 RVX_SampleClearcoatTransport(float3 normal, float3 wo, float roughness,
                                   float2 u, out float weight)
{
    weight = 0.0;
    const float no = dot(normal, wo);
    if (!(no > 0.0))
        return 0.0;

    // Sample GGX half-vectors around the surface normal, not the mirror ray.
    const float alpha = max(0.001, roughness * roughness);
    const float alpha2 = alpha * alpha;
    const float nh = sqrt((1.0 - u.x) / ((1.0 - u.x) + alpha2 * u.x));
    const float phi = 2.0 * RVX_DIFFUSE_GI_PI * u.y;
    const float3 axis = abs(normal.z) < 0.95 ? float3(0,0,1) : float3(1,0,0);
    const float3 t = normalize(cross(axis, normal));
    const float3 h = normal * nh + sqrt(max(0.0, 1.0 - nh * nh)) *
        (t * cos(phi) + cross(normal, t) * sin(phi));
    const float oh = dot(wo, h);
    if (!(oh > 0.0 && nh > 0.0))
        return 0.0;
    const float3 wi = normalize(reflect(-wo, h));
    const float ni = dot(normal, wi);
    if (!(ni > 0.0))
        return 0.0;

    // p(wi) = D(h) * nh / (4 * oh). D cancels in f * ni / p(wi).
    const float x = 1.0 - saturate(oh);
    const float fresnel = 0.04 + 0.96 * x*x*x*x*x;
    weight = fresnel * RVX_ClearcoatSmithG1(ni, alpha2) *
        RVX_ClearcoatSmithG1(no, alpha2) * oh / (no * nh);
    return wi;
}

#endif
