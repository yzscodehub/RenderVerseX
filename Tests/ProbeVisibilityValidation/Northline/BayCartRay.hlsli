// Four independent witness rays, excluded from the estimator counters:
// camera to receiver, short material lookup, direct visibility with
// identity, and the incident-light routine's own visibility segment.
void BayCartWitness(inout bool valid)
{
    const bool floorPanel = GIExtentSamplesSeed.z == 2;
    const float3 cameraPoint = floorPanel ? float3(-1.5412,0,-1.1654) : float3(-2.2258,0,.1832);
    const float3 lightPoint = floorPanel ? cameraPoint : float3(-2.005,0,.39);
    const float3 origin = GICameraAndDistance.xyz;
    const GIPayload eye = GITrace(origin,normalize(cameraPoint-origin));
    const GIPayload ground = GITrace(lightPoint+float3(0,.02,0),float3(0,-1,0));
    if (!eye.valid || !ground.valid || eye.hit != GI_DIFFUSE || ground.hit != GI_DIFFUSE)
    {
        valid = GIInvalid(0x4000000u);
        return;
    }

    RayDesc ray;
    ray.Origin = ground.position + ground.normal * GIEnvironmentAndBias.y;
    const float3 segment = BayPositionRange.xyz - ray.Origin;
    const float distance = length(segment);
    ray.Direction = segment / distance;
    ray.TMin = GIEnvironmentAndBias.z;
    ray.TMax = distance - ray.TMin;
    GIPayload blocker = (GIPayload)0;
    blocker.valid = 1;
    TraceRay(GIScene,RAY_FLAG_NONE,255,0,1,0,ray,blocker);
    BayStats stats = (BayStats)0;
    const float3 incoming = BayIncident(ground.position,ground.normal,ground.transport,
                                        BayColorPower.w,stats,valid);
    if (!blocker.valid || stats.shadow != 1 || stats.unsupported ||
        (blocker.hit != GI_DIFFUSE && blocker.hit != GI_MISS) ||
        stats.blocked != uint(blocker.hit == GI_DIFFUSE))
        valid = GIInvalid(0x4000000u);
    GIDiagnostics.Store4(256,uint4(asuint(eye.position),eye.hit));
    GIDiagnostics.Store4(272,uint4(eye.sourceIdentity,eye.valid));
    GIDiagnostics.Store4(288,uint4(asuint(blocker.position),blocker.hit));
    GIDiagnostics.Store4(304,uint4(blocker.sourceIdentity,blocker.valid));
    GIDiagnostics.Store4(320,uint4(asuint(ground.position),ground.hit));
    GIDiagnostics.Store4(336,asuint(float4(ground.normal,GIEnvironmentAndBias.y)));
    GIDiagnostics.Store4(352,uint4(asuint(ground.transport),ground.sourceIdentity.z));
    GIDiagnostics.Store4(368,asuint(float4(incoming,0)));
    GIDiagnostics.Store4(384,uint4(stats.shadow,stats.blocked,stats.unsupported,stats.lit));
    GIDiagnostics.Store4(400,uint4(asuint(origin),0x47323932u));
}
