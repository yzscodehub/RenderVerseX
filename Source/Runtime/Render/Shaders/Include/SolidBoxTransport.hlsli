#ifndef RVX_SOLID_BOX_TRANSPORT_HLSLI
#define RVX_SOLID_BOX_TRANSPORT_HLSLI

// The draw owner certifies the exact closed, rigid submesh. These planes
// are its geometry, never the conservative bounds of an arbitrary mesh.
struct RVXSolidBox
{
    float4 minimumVersion;
    float4 maximumOrientation;
    float4 worldToLocal[3];
};

struct RVXSolidExit
{
    float3 position;
    float pathLength;
    float3 direction;
    float transmission;
    float3 entryNormal;
    float3 exitNormal;
};

bool RVXSolidFinite(float3 v)
{
    return all((asuint(v) & 0x7fffffffu) < 0x7f800000u);
}

bool RVXSolidUnit(float3 v, out float3 result)
{
    result = 0.0;
    float scale = max(abs(v.x), max(abs(v.y), abs(v.z)));
    if (!RVXSolidFinite(v) || scale <= 0.0)
        return false;
    float3 scaled = v / scale;
    result = scaled * rsqrt(dot(scaled, scaled));
    return RVXSolidFinite(result);
}

float3 RVXSolidLocal(RVXSolidBox box, float4 v)
{
    return float3(dot(box.worldToLocal[0], v),
                  dot(box.worldToLocal[1], v),
                  dot(box.worldToLocal[2], v));
}

// The gradients of object coordinates are the rows of worldToLocal.
// Their signs already account for mirrors; never flip the normals twice.
bool RVXSolidFace(RVXSolidBox box, float3 local, float3 width, out float3 outward)
{
    outward = 0.0;
    const float tolerance = 2.0e-5;
    const float3 p = (local - box.minimumVersion.xyz) / width;
    if (!RVXSolidFinite(p) || any(p < -tolerance) || any(p > 1.0 + tolerance))
        return false;
    float3 side = step(1.0 - tolerance, p) - step(p, tolerance);
    if (dot(side, side) != 1.0)
        return false; // interior, ambiguous edge or corner
    return RVXSolidUnit(side.x * box.worldToLocal[0].xyz +
                        side.y * box.worldToLocal[1].xyz +
                        side.z * box.worldToLocal[2].xyz, outward);
}

// N faces the incoming medium. eta = n_in/n_out. Return power transmitted
// at one lossless, smooth dielectric interface, averaged over s and p.
bool RVXSolidInterface(float3 incident, float3 N, float eta,
                       out float3 transmitted, out float power)
{
    transmitted = 0.0;
    power = 0.0;
    const float ci = -dot(incident, N);
    if (ci <= 0.0 || eta <= 0.0)
        return false;
    const float3 parallelPart = eta * (incident + ci * N);
    const float sin2 = dot(parallelPart, parallelPart);
    if (!isfinite(sin2) || sin2 >= 1.0)
        return false; // TIR or tangent exit
    const float ct = sqrt(1.0 - sin2);
    const float rs = (eta * ci - ct) / (eta * ci + ct);
    const float rp = (ci - eta * ct) / (ci + eta * ct);
    power = 1.0 - 0.5 * (rs * rs + rp * rp);
    if (!isfinite(power) || power <= 0.0 || power > 1.0)
        return false;
    return RVXSolidUnit(parallelPart - ct * N, transmitted);
}

// Raster interpolation followed by an inverse translation can lose more
// than the local face tolerance, especially on a very thin, displaced box.
// Use a forward-error bound for that specific affine dot product. Only
// correct a uniquely identified plane, along the actual camera ray.
bool RVXRecoverSolidEntry(RVXSolidBox box, float3 width, float3 incident,
                          inout float3 entry, out float3 local, out float3 normal)
{
    normal = 0.0;
    local = RVXSolidLocal(box, float4(entry, 1.0));
    if (!RVXSolidFinite(local))
        return false;
    float3 lo = box.minimumVersion.xyz;
    float3 hi = box.maximumOrientation.xyz;
    float4 magnitude = float4(abs(entry), 1.0);
    float3 absoluteTerms = float3(dot(abs(box.worldToLocal[0]), magnitude),
                                  dot(abs(box.worldToLocal[1]), magnitude),
                                  dot(abs(box.worldToLocal[2]), magnitude));
    // Eight single-precision epsilons cover the interpolated coordinate
    // plus the four-term dot. Never move an arbitrary point to a face.
    float3 tolerance = min(width * 0.001,
        max(width * 2.0e-5, absoluteTerms * 9.5367431640625e-7));
    float3 nearLo = step(abs(local - lo), tolerance);
    float3 nearHi = step(abs(hi - local), tolerance);
    float3 axes = nearLo + nearHi;
    if (!RVXSolidFinite(absoluteTerms) || dot(axes, axes) != 1.0)
        return false;
    float3 plane = nearLo * lo + nearHi * hi;
    float3 ray = RVXSolidLocal(box, float4(incident, 0.0));
    float speed = dot(axes, ray);
    if (!RVXSolidFinite(ray) || speed == 0.0)
        return false;
    float correction = dot(axes, plane - local) / speed;
    if (!isfinite(correction))
        return false;
    entry += incident * correction;
    local = lerp(local + ray * correction, plane, axes);
    return RVXSolidFinite(entry) && RVXSolidFace(box, local, width, normal);
}

bool RVXTraceSolidBox(RVXSolidBox box, float3 eye, float3 entry, float ior,
                      out RVXSolidExit exitSample)
{
    exitSample = (RVXSolidExit)0;
    const float orientation = box.maximumOrientation.w;
    const float3 lo = box.minimumVersion.xyz;
    const float3 hi = box.maximumOrientation.xyz;
    const float3 width = hi - lo;
    if (asuint(box.minimumVersion.w) != 0x3f800000u ||
        (asuint(orientation) & 0x7fffffffu) != 0x3f800000u ||
        (asuint(ior) & 0x7fffffffu) >= 0x7f800000u || ior < 1.0 ||
        !RVXSolidFinite(eye) || !RVXSolidFinite(entry) ||
        !RVXSolidFinite(lo) || !RVXSolidFinite(hi) || !RVXSolidFinite(width) ||
        any(width <= 0.0) || !RVXSolidFinite(float3(
            box.worldToLocal[0].w, box.worldToLocal[1].w, box.worldToLocal[2].w)))
        return false;

    float3 rowX, rowY, rowZ;
    if (!RVXSolidUnit(box.worldToLocal[0].xyz, rowX) ||
        !RVXSolidUnit(box.worldToLocal[1].xyz, rowY) ||
        !RVXSolidUnit(box.worldToLocal[2].xyz, rowZ))
        return false;
    if (orientation * dot(rowX, cross(rowY, rowZ)) <= 1.0e-6)
        return false;

    float3 origin;
    const float3 localEye = RVXSolidLocal(box, float4(eye, 1.0));
    if (!RVXSolidFinite(localEye) || (all(localEye >= lo) && all(localEye <= hi)))
        return false;
    float3 incident, entryNormal;
    if (!RVXSolidUnit(entry - eye, incident) ||
        !RVXRecoverSolidEntry(box, width, incident, entry, origin, entryNormal))
        return false;
    // For a convex solid a point on one face with the eye strictly on
    // its exterior side is necessarily the first crossing of that ray.
    float3 inside;
    float entryPower;
    if (!RVXSolidInterface(incident, entryNormal, 1.0 / ior, inside, entryPower))
        return false;

    // Keep the transformed direction in local units per WORLD metre.
    // Parallel axes contribute no bound. A tied exit fails the face test.
    const float3 delta = RVXSolidLocal(box, float4(inside, 0.0));
    if (!RVXSolidFinite(delta))
        return false;
    float metres = 0.0;
    [unroll] for (uint axis = 0u; axis < 3u; ++axis)
    {
        if (delta[axis] != 0.0)
        {
            const float plane = delta[axis] > 0.0 ? hi[axis] : lo[axis];
            const float t = (plane - origin[axis]) / delta[axis];
            if (t <= 0.0)
                return false;
            if (isfinite(t) && (metres == 0.0 || t < metres))
                metres = t;
        }
    }
    if (metres <= 0.0 || !isfinite(metres))
        return false;
    const float3 position = entry + metres * inside;
    if (!RVXSolidFinite(position) || all(position == entry))
        return false;
    float3 exitNormal;
    if (!RVXSolidFace(box, origin + delta * metres, width, exitNormal))
        return false;
    float3 outgoing;
    float exitPower;
    if (!RVXSolidInterface(inside, -exitNormal, ior, outgoing, exitPower))
        return false;
    exitSample.position = position;
    exitSample.pathLength = metres;
    exitSample.direction = outgoing;
    exitSample.transmission = entryPower * exitPower;
    exitSample.entryNormal = entryNormal;
    exitSample.exitNormal = exitNormal;
    return true;
}

#endif
