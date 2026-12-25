// Isolated G2.7 receiver lookup. The 58-word G1 counter record precedes
// the host control words, the GPU copy of the probe field, and the audit.
static const uint RVX_ROOM_CAMERA_MAGIC = 0x47323731u;
static const uint RVX_ROOM_CAMERA_FIELD_OFFSET = 256u;
static const uint RVX_ROOM_CAMERA_AUDIT_OFFSET = 4880u;
static const uint RVX_ROOM_CAMERA_BYTES = 127760u;
static const uint RVX_ROOM_CAMERA_SIDE = 17u;
static const uint2 RVX_ROOM_CAMERA_EXTENT = uint2(2560u, 1440u);
static const uint2 RVX_ROOM_CAMERA_RECT_MIN = uint2(1824u, 80u);
static const uint2 RVX_ROOM_CAMERA_RECT_MAX = uint2(1904u, 128u);

bool GIRoomCameraHeader(out uint applyProbe, out uint fieldReady)
{
    applyProbe = 0;
    fieldReady = 0;
    uint bytes = 0;
    GIDiagnostics.GetDimensions(bytes);
    if (bytes != RVX_ROOM_CAMERA_BYTES)
        return false;

    const uint4 header = GIDiagnostics.Load4(232u);
    const uint2 extentTail = GIDiagnostics.Load2(248u);
    if (header.x != RVX_ROOM_CAMERA_MAGIC || header.y > 1u || header.z > 1u ||
        any(uint2(header.w, extentTail.x) != RVX_ROOM_CAMERA_EXTENT) ||
        any(GIExtentSamplesSeed.xy != RVX_ROOM_CAMERA_EXTENT) || extentTail.y > 2u)
        return false;

    applyProbe = header.y;
    fieldReady = header.z;
    return true;
}

float4 GIRoomCameraLoadProbe(uint2 grid)
{
    // Probe positions are indexed X-major. The second coordinate is world Z.
    const uint index = grid.x * RVX_ROOM_CAMERA_SIDE + grid.y;
    return asfloat(GIDiagnostics.Load4(RVX_ROOM_CAMERA_FIELD_OFFSET + 16u * index));
}

bool GIRoomCameraValidProbe(float4 probe)
{
    return all(isfinite(probe)) && probe.x >= 0.0 && probe.y >= 0.0 &&
        probe.z == 0.0 && probe.w == 1024.0;
}

bool GIRoomCameraLookup(uint2 pixel, float3 position, float3 normal, float3 response,
    float3 referenceIncoming, inout bool valid, out float3 probeIncoming)
{
    probeIncoming = 0.0;
    const bool receiver = all(abs(position - GIPointReceiverCenter.xyz) <= GIPointReceiverHalfExtent.xyz) &&
        dot(normal, GIPointReceiverNormalCos.xyz) > GIPointReceiverNormalCos.w;
    if (!receiver)
        return false;

    uint applyProbe, fieldReady;
    if (!GIRoomCameraHeader(applyProbe, fieldReady) ||
        any(pixel < RVX_ROOM_CAMERA_RECT_MIN) || any(pixel >= RVX_ROOM_CAMERA_RECT_MAX))
        return valid = GIInvalid(GI_POINT_INVALID);

    const float spp = float(GIExtentSamplesSeed.z);
    const float referenceRadiance = response.x * referenceIncoming.x / spp;
    if (!isfinite(referenceRadiance) || referenceRadiance < 0.0)
        return valid = GIInvalid(GI_POINT_INVALID);

    // -1 denotes fallback. A qualified zero-radiance sample is still valid.
    float probeRadiance = -1.0;
    if (fieldReady != 0u)
    {
        const float2 center = GIPointReceiverCenter.xz;
        const float2 halfExtent = GIPointReceiverHalfExtent.xz;
        const float2 uv = saturate((position.xz - center + halfExtent) / (2.0 * halfExtent));
        const float2 grid = uv * float(RVX_ROOM_CAMERA_SIDE - 1u);
        const uint2 cell = min(uint2(grid), RVX_ROOM_CAMERA_SIDE - 2u);
        const float2 weight = grid - float2(cell);
        const float4 a = GIRoomCameraLoadProbe(cell);
        const float4 b = GIRoomCameraLoadProbe(cell + uint2(1u, 0u));
        const float4 c = GIRoomCameraLoadProbe(cell + uint2(0u, 1u));
        const float4 d = GIRoomCameraLoadProbe(cell + uint2(1u, 1u));
        if (!GIRoomCameraValidProbe(a) || !GIRoomCameraValidProbe(b) ||
            !GIRoomCameraValidProbe(c) || !GIRoomCameraValidProbe(d))
            return valid = GIInvalid(GI_POINT_INVALID);

        // Keep valid black samples. If both zero and lit corners occur,
        // interpolation has insufficient support at this discontinuity.
        // The original reference then remains responsible for this pixel.
        const float low = min(min(a.x, b.x), min(c.x, d.x));
        const float high = max(max(a.x, b.x), max(c.x, d.x));
        if (GIDiagnostics.Load(252u) == 2u && low == 0.0 && high > 0.0)
        {
            const uint2 cellPixel = pixel - RVX_ROOM_CAMERA_RECT_MIN;
            const uint record = RVX_ROOM_CAMERA_AUDIT_OFFSET + (cellPixel.y * 80u + cellPixel.x) * 16u;
            GIDiagnostics.Store4(record, asuint(float4(position.x, position.z, referenceRadiance, -2.0)));
            return false;
        }
        probeRadiance = lerp(lerp(a.x, b.x, weight.x), lerp(c.x, d.x, weight.x), weight.y);
        if (!isfinite(probeRadiance) || probeRadiance < 0.0 ||
            !all(isfinite(response)) || any(response <= 0.0))
            return valid = GIInvalid(GI_POINT_INVALID);

        // The stored scalar already contains the ceiling diffuse response
        // and division by pi. Undo the forthcoming per-channel response and
        // samples-per-pixel normalization before adding to the no-lamp sum.
        probeIncoming = (probeRadiance * spp) / response;
        if (!all(isfinite(probeIncoming)))
            return valid = GIInvalid(GI_POINT_INVALID);
    }

    const uint2 local = pixel - RVX_ROOM_CAMERA_RECT_MIN;
    const uint stride = RVX_ROOM_CAMERA_RECT_MAX.x - RVX_ROOM_CAMERA_RECT_MIN.x;
    const uint address = RVX_ROOM_CAMERA_AUDIT_OFFSET + (local.y * stride + local.x) * 16u;
    GIDiagnostics.Store4(address, uint4(asuint(position.x), asuint(position.z),
        asuint(referenceRadiance), asuint(probeRadiance)));
    return applyProbe != 0u && fieldReady != 0u;
}
