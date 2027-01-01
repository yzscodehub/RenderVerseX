#ifndef RVX_SSR_GRID_WALK_HLSLI
#define RVX_SSR_GRID_WALK_HLSLI

// Trace and resolve must select the same receiver. A half-size texel
// center lies on a full-size integer boundary; avoid round trips through UV.
uint RVX_RoutePixel(uint texel, uint fullSize, uint traceSize)
{
    texel = min(texel, traceSize - 1u);
    if (traceSize == fullSize) return texel;
    const uint center = 2u * texel + 1u;
    if (fullSize == 2u * traceSize) return min(center, fullSize - 1u);
    return min((center * fullSize) / (2u * traceSize), fullSize - 1u);
}

uint2 RVX_RouteReceiver(uint2 texel, uint2 fullSize, uint2 traceSize)
{
    return uint2(RVX_RoutePixel(texel.x, fullSize.x, traceSize.x),
                 RVX_RoutePixel(texel.y, fullSize.y, traceSize.y));
}

// Homogeneous ray parameterization. Project points and solve exits using
// the same coefficients. Carry the last crossed face in integer space;
// displacing a UV by an epsilon is unreliable at large render extents.
struct RVX_GridRay
{
    float4 clipOrigin;
    float4 clipDirection;
    float originZ;
    float directionZ;
};

float2 RVX_GridUV(RVX_GridRay ray, float t, out bool valid)
{
    precise float4 clip = ray.clipOrigin + t * ray.clipDirection;
    precise float2 ndc = clip.xy / max(clip.w,RVX_SSR_EPSILON);
    precise float2 uv = float2(ndc.x,-ndc.y)*0.5+0.5;
    valid = clip.w > RVX_SSR_EPSILON && all(uv >= 0) && all(uv <= 1);
    return uv;
}

float RVX_GridDepth(RVX_GridRay ray, float t)
{
    precise float z = ray.originZ + t * ray.directionZ;
    return max(z,0.0);
}

float RVX_GridExit(float axisOrigin, float axisDirection, float wOrigin, float wDirection,
                   float ndc, float direction, float beyond)
{
    precise float denominator = axisDirection - ndc*wDirection;
    // A parallel ray, or an intersection behind the eye, cannot enter
    // the cell on the other side of this face while clip.w remains positive.
    if (denominator*direction <= 0.0) return beyond;
    precise float distance = (ndc*wOrigin-axisOrigin)/denominator;
    return isfinite(distance) ? distance : beyond;
}

bool RVX_GridCandidate(RVX_GridRay ray, uint2 extent, uint2 cell, float surface,
                       float t, out float2 hitUV, out float hitDistance)
{
    bool projected;
    hitUV = RVX_GridUV(ray,t,projected);
    hitDistance = t;
    if (!projected || any(RVX_TexelFromUV(hitUV,extent) != cell)) return false;
    const float delta = RVX_GridDepth(ray,t)-surface;
    return isfinite(delta) && abs(delta)<=TraceParameters.y;
}

bool RVX_GridRefine(RVX_GridRay ray, uint2 extent, uint2 cell, float surface,
                    float front, float back, out float2 hitUV, out float hitDistance)
{
    // This interval is entirely inside one mip-zero texel. Keep its depth
    // fixed through refinement, including when an exit projects into a neighbor.
    const float entry = front;
    const float exitT = back;
    const float nearZ = surface-TraceParameters.y;
    const uint steps = min(TraceControl.y,16u);
    [loop] for (uint i=0; i<steps; ++i)
    {
        precise float t = (front+back)*0.5;
        if (RVX_GridDepth(ray,t) >= nearZ) back=t;
        else front=t;
    }
    if (RVX_GridCandidate(ray,extent,cell,surface,back,hitUV,hitDistance)) return true;

    // A steep, receding ray can enter the depth slab in a smaller fraction
    // of the leaf than the last bisection step. Test an interior point of
    // the clipped slab, never the next cell or the far-depth sentinel.
    if (ray.directionZ<=0 || RVX_GridDepth(ray,entry)>=nearZ ||
        RVX_GridDepth(ray,exitT)<nearZ) return false;
    precise float a = max(entry,(nearZ-ray.originZ)/ray.directionZ);
    precise float b = min(exitT,(surface+TraceParameters.y-ray.originZ)/ray.directionZ);
    precise float t = (a+b)*0.5;
    if (!(b>a && isfinite(t) && t>=entry && t<exitT)) return false;
    return RVX_GridCandidate(ray,extent,cell,surface,t,hitUV,hitDistance);
}

bool RVX_GridTrace(float3 origin, float3 direction, uint2 extent,
                   out float2 hitUV, out float hitDistance)
{
    hitUV = 0;
    hitDistance = 0;
    const uint maxSteps = clamp(TraceControl.x,1u,256u);
    const uint top = min(max(TraceControl.z,1u)-1u,5u);
    const float limit = TraceParameters.x;
    precise float travel = max(TraceParameters.y*0.5,limit/(float(maxSteps)*exp2(float(top))));
    const float3 forward = RVX_SafeNormalize(CameraForward.xyz,float3(0,0,-1));
    RVX_GridRay ray;
    ray.clipOrigin = mul(ViewProjection,float4(origin,1));
    ray.clipDirection = mul(ViewProjection,float4(direction,0));
    ray.originZ = dot(origin-CameraPosition.xyz,forward);
    ray.directionZ = dot(direction,forward);
    bool projected;
    const float2 start = RVX_GridUV(ray,travel,projected);
    if (!projected || travel>=limit) return false;
    precise float2 derivative = (ray.clipDirection.xy*ray.clipOrigin.w -
                                  ray.clipOrigin.xy*ray.clipDirection.w)*float2(1,-1);
    const int2 step = int2(sign(derivative));
    if (all(step==0)) return false;
    uint2 cursor = RVX_TexelFromUV(start,extent);
    uint mip=0;
    bool hasFront=false;
    [loop] for (uint i=0; i<maxSteps && travel<limit; ++i)
    {
        const uint2 size = max(extent >> mip,1u);
        const uint2 cell = min(cursor >> mip,size-1u);
        const uint2 first = cell << mip;
        const uint2 end = uint2(cell.x+1u<size.x ? (cell.x+1u)<<mip : extent.x,
                                cell.y+1u<size.y ? (cell.y+1u)<<mip : extent.y);
        const uint2 face = uint2(step.x>0 ? end.x : first.x,step.y>0 ? end.y : first.y);
        precise float2 ndc = (float2(face)/float2(extent))*2.0-1.0;
        const float tx=RVX_GridExit(ray.clipOrigin.x,ray.clipDirection.x,ray.clipOrigin.w,
                                     ray.clipDirection.w,ndc.x,float(step.x),limit+1.0);
        const float ty=RVX_GridExit(ray.clipOrigin.y,ray.clipDirection.y,ray.clipOrigin.w,
                                     ray.clipDirection.w,-ndc.y,-float(step.y),limit+1.0);
        const float exitT=min(limit,min(tx,ty));
        const float surface=HiZPyramid.Load(int3(cell,mip));
        const float farZ=surface-TraceParameters.y;
        const float entryZ=RVX_GridDepth(ray,travel);
        // PSHiZBase caps background and out-of-range geometry at limit.
        // A minimum at the cap contains no usable on-screen surface.
        const bool clear=surface>=limit || max(entryZ,RVX_GridDepth(ray,exitT)) < farZ;
        if (exitT>travel)
        {
            if (!clear && mip!=0)
            {
                // Refine the current interval without advancing the cursor.
                --mip;
                continue;
            }
            if (clear)
            {
                hasFront=true;
                mip=min(mip+1u,top);
            }
            else
            {
                if ((hasFront || entryZ<farZ) &&
                    RVX_GridRefine(ray,extent,cell,surface,travel,exitT,hitUV,hitDistance)) return true;
                hasFront=false;
            }
        }
        if (exitT>=limit) break;
        // The crossed axis is exact even if recomputing its UV would
        // round back to the old cell. A corner crosses both axes. The
        // other axis stays inside the old span until its own crossing.
        travel=max(travel,exitT);
        const float2 uv=RVX_GridUV(ray,travel,projected);
        if (!projected) break;
        int2 entered=int2(clamp(RVX_TexelFromUV(uv,extent),first,end-1u));
        if (tx<=ty) entered.x=int(face.x)-(step.x<0 ? 1 : 0);
        if (ty<=tx) entered.y=int(face.y)-(step.y<0 ? 1 : 0);
        if (any(entered<0) || any(entered>=int2(extent))) break;
        cursor=uint2(entered);
    }
    return false;
}

#endif
