#pragma once

namespace RVX::Test::Grid
{
    // One invocation owns one complete patch. Read only immutable metadata for
    // this submission. Feedback is a request, never proof of page residency.
    inline constexpr const char* RVX_STREAM_CS = R"(
        StructuredBuffer<uint> Groups : register(t0);
        RWStructuredBuffer<uint> Arguments : register(u1);
        StructuredBuffer<float4> View : register(t2);
        RWStructuredBuffer<uint> Feedback : register(u3);

        bool Outside(float4 plane, float3 center, float3 halfSize)
        {
            return dot(plane.xyz,center)+plane.w+dot(abs(plane.xyz),halfSize) < -0.00001;
        }

        float Scale(float4 axis, float4 w, float3 center, float3 halfSize, float minW)
        {
            const float maxA = abs(dot(center, axis.xyz) + axis.w) + dot(halfSize, abs(axis.xyz));
            return (abs(axis.y) + maxA * abs(w.y) / minW) / minW;
        }

        [numthreads(64,1,1)]
        void CSMain(uint3 tid : SV_DispatchThreadID)
        {
            uint words, stride;
            Groups.GetDimensions(words, stride);
            const uint id = tid.x;
            if (id >= words/24u)
                return;
            const uint data = id*24u;
            const float3 low = asfloat(uint3(Groups[data], Groups[data+1], Groups[data+2]));
            const float3 high = asfloat(uint3(Groups[data+3], Groups[data+4], Groups[data+5]));
            const float3 center = (low+high)*0.5;
            const float3 halfSize = (high-low)*0.5;
            const float4 x = View[0], y = View[1], z = View[2], w = View[3];
            const bool culled = Outside(w+x,center,halfSize) || Outside(w-x,center,halfSize) ||
                                Outside(w+y,center,halfSize) || Outside(w-y,center,halfSize) ||
                                Outside(z,center,halfSize) || Outside(w-z,center,halfSize);
            uint desired = 4u, selected = 4u;
            uint count = 0, first = 0, base = 0;
            if (!culled)
            {
                desired = 0;
                const float minW = dot(center,w.xyz)+w.w-dot(halfSize,abs(w.xyz));
                const float minZ = dot(center,z.xyz)+z.w-dot(halfSize,abs(z.xyz));
                if (minW > 0.000001 && minZ > 0.000001)
                {
                    const uint prior = Groups[data+10];
                    const float rate = length(float2(1280*Scale(x,w,center,halfSize,minW),
                                                       720*Scale(y,w,center,halfSize,minW)));
                    [unroll]
                    for (uint i=1; i<=3; ++i)
                    {
                        const float threshold = i > prior ? 0.8 : 1.0;
                        // A small safety margin handles float32 boundary cases.
                        if (asfloat(Groups[data+6+i])*rate <= threshold*0.99999)
                            desired = i;
                    }
                }
                // Replace a whole group at once. The pinned level 3 is always
                // valid even after a teleport or a damaged detail page.
                for (uint level=desired; level<=3; ++level)
                {
                    const uint entry = data+12+level*3;
                    if (Groups[entry] == 0)
                        continue;
                    selected = level;
                    count = Groups[entry];
                    first = Groups[entry+1];
                    base = Groups[entry+2];
                    break;
                }
            }
            Feedback[id*2] = desired;
            Feedback[id*2+1] = selected;
            const uint at = id*5;
            Arguments[at] = count;
            Arguments[at+1] = 1u;
            Arguments[at+2] = first;
            Arguments[at+3] = base;
            Arguments[at+4] = 0u;
        }
    )";
}
