#pragma once

namespace RVX::Test::Visibility
{
    inline constexpr const char* RVX_SOURCE = R"(
        StructuredBuffer<float4> ViewRows : register(t0);
        StructuredBuffer<uint> Vertices : register(t1);
        StructuredBuffer<uint> Indices : register(t2);
        Texture2D<uint> VisibilityIDs : register(t3);

        struct Vertex
        {
            float4 clip;
            float4 delta;
            float3 normal;
            float2 uv;
            uint material;
        };

        struct Reference
        {
            float4 position : SV_Position;
            float4 currentClip : TEXCOORD0;
            float4 clipDelta : TEXCOORD1;
            float3 normal : TEXCOORD2;
            float2 uv : TEXCOORD3;
            nointerpolation uint material : TEXCOORD4;
            nointerpolation uint id : TEXCOORD5;
        };

        struct Visibility
        {
            float4 position : SV_Position;
            nointerpolation uint id : TEXCOORD0;
#if RVX_VB_CORRECT
            noperspective float2 basis : TEXCOORD1;
#endif
        };

        struct Attachments
        {
            uint2 identity : SV_Target0;
            float4 normalU : SV_Target1;
            float4 velocityV : SV_Target2;
            float4 gradients : SV_Target3;
        };

        bool Layout(out uint indexCount, out uint vertexCount)
        {
            uint rows, words, rowStride, wordStride, indexStride;
            ViewRows.GetDimensions(rows, rowStride);
            Vertices.GetDimensions(words, wordStride);
            Indices.GetDimensions(indexCount, indexStride);
            vertexCount = words / 9u;
            return rows == 8u && rowStride == 16u && wordStride == 4u && indexStride == 4u &&
                   words % 9u == 0u && indexCount % 3u == 0u;
        }

        // The caller has already checked the index-buffer offset. Validate
        // the index before multiplying by the nine-word vertex stride.
        bool Fetch(uint offset, uint vertexCount, out Vertex v)
        {
            v = (Vertex)0;
            const uint vertex = Indices[offset];
            if (vertex >= vertexCount) return false;
            const uint base = vertex * 9u;
            const float4 p = float4(asfloat(uint3(Vertices[base], Vertices[base+1u], Vertices[base+2u])), 1.0);
            precise float4 clip = float4(dot(ViewRows[0], p), dot(ViewRows[1], p),
                                         dot(ViewRows[2], p), dot(ViewRows[3], p));
            v.clip = clip;
            v.delta = float4(dot(ViewRows[0] - ViewRows[4], p), dot(ViewRows[1] - ViewRows[5], p),
                             dot(ViewRows[2] - ViewRows[6], p), dot(ViewRows[3] - ViewRows[7], p));
            v.normal = asfloat(uint3(Vertices[base+3u], Vertices[base+4u], Vertices[base+5u]));
            v.uv = asfloat(uint2(Vertices[base+6u], Vertices[base+7u]));
            v.material = Vertices[base+8u];
            return all(isfinite(p)) && all(isfinite(v.clip));
        }

        Vertex DrawVertex(uint vertexId)
        {
            uint indexCount, vertexCount;
            Vertex v = (Vertex)0;
            if (!Layout(indexCount, vertexCount) || vertexId >= indexCount) return v;
            if (!Fetch(vertexId, vertexCount, v)) return (Vertex)0;
            return v;
        }

        Reference VSReference(uint vertexId : SV_VertexID)
        {
            Vertex v = DrawVertex(vertexId);
            Reference output;
            output.position = output.currentClip = v.clip;
            output.clipDelta = v.delta;
            output.normal = v.normal;
            output.uv = v.uv;
            output.material = v.material;
            output.id = vertexId / 3u + 1u;
            return output;
        }

        Visibility VSVisibility(uint vertexId : SV_VertexID)
        {
            Vertex v = DrawVertex(vertexId);
            Visibility output;
            output.position = v.clip;
            output.id = vertexId / 3u + 1u;
#if RVX_VB_CORRECT
            output.basis = float2(vertexId % 3u == 1u, vertexId % 3u == 2u);
#endif
            return output;
        }

        float2 RasterSubpixels(float4 p);

        float GridStep(uint trit)
        {
            return trit == 1u ? 1.0 : trit == 2u ? -1.0 : 0.0;
        }

        float3 GridOffset(uint code)
        {
            return float3(GridStep(code%3u), GridStep((code/3u)%3u), GridStep(code/9u));
        }

#if RVX_VB_CORRECT
        // A screen-linear basis has a known center and unit pixel increments.
        // Fit only a +/-1 subpixel correction for each of the three corners.
        // High bits hold two base-three triplets. No material or reference
        // attachment is read by this pass.
        uint FitAxis(float3 q, float2 basis, float2 dx, float2 dy, float2 axis)
        {
            const float2 edge = q.yz-q.xx;
            const float3 residual = float3(q.x+dot(basis,edge),dot(dx,edge),dot(dy,edge)) -
                                    float3(0.0,axis*256.0);
            const float3 scale = rcp(float3(1.0, max(1.0,abs(dx.x)+abs(dx.y)),
                                           max(1.0,abs(dy.x)+abs(dy.y))));
            const float3 original = residual*scale;
            const float error = dot(original,original);
            if (!isfinite(error)) return 27u;
            if (error < 1.e-6) return 0u;
            float best = error;
            // Zero is a real candidate. Do not also count it as its own
            // runner-up when the other axis needs a valid adjustment.
            float second = 3.402823466e+38;
            uint chosen = 0u;
            [loop] for (uint trial=1u; trial<27u; ++trial)
            {
                const float3 change = GridOffset(trial);
                const float2 e = change.yz-change.xx;
                const float3 adjustment = float3(change.x+dot(basis,e),dot(dx,e),dot(dy,e));
                const float3 difference = (residual+adjustment)*scale;
                const float cost = dot(difference,difference);
                if (cost < best)
                {
                    second = best;
                    best = cost;
                    chosen = trial;
                }
                else
                    second = min(second,cost);
            }
            return best <= .0025 && 4.0*best < second && second > best+1.e-10 ? chosen : 27u;
        }
#endif

        uint PSVisibility(Visibility input) : SV_Target0
        {
#if RVX_VB_CORRECT
            const float2 dx = ddx_fine(input.basis);
            const float2 dy = ddy_fine(input.basis);
            uint count, vertices;
            if (!Layout(count, vertices) || input.id == 0u || input.id > count/3u ||
                input.id > 0x003fffffu) return 0xffffffffu;
            const uint first = (input.id-1u)*3u;
            Vertex a,b,c;
            if (!Fetch(first,vertices,a)) return 0xffffffffu;
            if (!Fetch(first+1u,vertices,b)) return 0xffffffffu;
            if (!Fetch(first+2u,vertices,c)) return 0xffffffffu;
            const float3 w = float3(a.clip.w,b.clip.w,c.clip.w);
            const float3 z = float3(a.clip.z,b.clip.z,c.clip.z);
            if (any(w<=1.e-5) || any(z<0.0) || any(z>w) ||
                any(abs(a.clip.xy)>8.0*a.clip.w) || any(abs(b.clip.xy)>8.0*b.clip.w) ||
                any(abs(c.clip.xy)>8.0*c.clip.w))
                return input.id | (730u<<22u);
            const float2 center = input.position.xy*256.0;
            const float2 p = RasterSubpixels(a.clip)-center;
            const float2 q = RasterSubpixels(b.clip)-center;
            const float2 r = RasterSubpixels(c.clip)-center;
            const uint x = FitAxis(float3(p.x,q.x,r.x),input.basis,dx,dy,float2(1,0));
            const uint y = FitAxis(float3(p.y,q.y,r.y),input.basis,dx,dy,float2(0,1));
            if (x>=27u || y>=27u) return input.id | (729u<<22u);
            const float3 ax = float3(p.x,q.x,r.x)+GridOffset(x);
            const float3 ay = float3(p.y,q.y,r.y)+GridOffset(y);
            if (abs((ax.y-ax.x)*(ay.z-ay.x)-(ay.y-ay.x)*(ax.z-ax.x))<.5)
                return input.id | (729u<<22u);
            return input.id | ((x+27u*y)<<22u);
#else
            return input.id;
#endif
        }

        Attachments Invalid(uint id, float status)
        {
            Attachments output = (Attachments)0;
            output.identity.x = id;
            output.velocityV.w = status;
            return output;
        }

        Attachments Surface(uint id, uint material, float3 normal, float2 uv, float4 currentClip,
                            float4 clipDelta, float4 gradients)
        {
            if (!all(isfinite(normal)) || !all(isfinite(uv)) || !all(isfinite(currentClip)) ||
                !all(isfinite(clipDelta)) || !all(isfinite(gradients)) || currentClip.w <= 0.0)
                return Invalid(id, -5.0);
            float2 velocity = 0;
            float previousW = currentClip.w - clipDelta.w;
            if (previousW > 1.e-5 && currentClip.w > 1.e-5)
                velocity = (clipDelta.xy - currentClip.xy * (clipDelta.w / currentClip.w)) / previousW;
            if (!isfinite(previousW) || !all(isfinite(velocity))) return Invalid(id, -5.0);
            Attachments output;
            output.identity = uint2(id, material);
            output.normalU = float4(normal, uv.x);
            output.velocityV = float4(velocity, uv.y, 1.0);
            output.gradients = gradients;
            return output;
        }

        Attachments PSReference(Reference input)
        {
            const float4 gradients = float4(ddx_fine(input.uv), ddy_fine(input.uv));
            return Surface(input.id, input.material, input.normal, input.uv,
                           input.currentClip, input.clipDelta, gradients);
        }

        float4 VSFullScreen(uint vertexId : SV_VertexID) : SV_Position
        {
            const float x = vertexId == 1u ? 3.0 : -1.0;
            const float y = vertexId == 2u ? 3.0 : -1.0;
            return float4(x, RVX_VB_Y_SIGN * y, 0.0, 1.0);
        }

        float2 NativeNDC(float2 position)
        {
            return float2((position.x * 2.0 - 2560.0) / 2560.0,
                          RVX_VB_Y_SIGN * (position.y * 2.0 - 1440.0) / 1440.0);
        }

        float Area(float2 a, float2 b)
        {
            return a.x * b.y - a.y * b.x;
        }

        // Solve sum(lambda * (clip.xy - q * clip.w)) = 0, sum(lambda) = 1.
        // These are object-space weights even for a vertex on the eye plane.
        // The two helper points may lie outside the primitive. Never clamp.
        bool Weights(float4 a, float4 b, float4 c, float2 q, out float3 weights)
        {
            weights = 0;
            const float2 u = mad(-q, a.ww, a.xy);
            const float2 v = mad(-q, b.ww, b.xy);
            const float2 w = mad(-q, c.ww, c.xy);
            const float3 areas = float3(Area(v, w), Area(w, u), Area(u, v));
            const float sum = areas.x + areas.y + areas.z;
            const float magnitude = dot(abs(areas), float3(1, 1, 1));
            if (!isfinite(sum) || !isfinite(magnitude) || abs(sum) <= max(1.e-30, 1.e-7 * magnitude))
                return false;
            weights = areas / sum;
            return all(isfinite(weights));
        }

        // Use snapped XY only for interpolation, retaining original clips
        // for velocity. The reference and visibility passes do not use this.
        float2 RasterSubpixels(float4 p)
        {
            const float2 scale = float2(1280.0, RVX_VB_Y_SIGN * 720.0);
            return round(mad(p.xy * rcp(p.w), scale, float2(1280.0,720.0)) * 256.0);
        }

        bool AtPixel(float4 a, float4 b, float4 c, float2 position, uint correction, out float3 weights)
        {
#if RVX_VB_SNAP
            // A clipped polygon can have new vertices. Keep the homogeneous
            // solve for near/far cuts or outside our bounded projection.
            const float3 clipW = float3(a.w,b.w,c.w);
            const float3 clipZ = float3(a.z,b.z,c.z);
            if (all(clipW > 1.e-5) && all(clipZ >= 0.0) && all(clipZ <= clipW) &&
                all(abs(a.xy) <= 8.0*a.w) && all(abs(b.xy) <= 8.0*b.w) && all(abs(c.xy) <= 8.0*c.w))
            {
                const float2 center = position * 256.0;
                const float3 x = GridOffset(correction%27u);
                const float3 y = GridOffset(correction/27u);
                const float2 u = RasterSubpixels(a)-center+float2(x.x,y.x);
                const float2 v = RasterSubpixels(b)-center+float2(x.y,y.y);
                const float2 w = RasterSubpixels(c)-center+float2(x.z,y.z);
                const float3 area = float3(Area(v,w), Area(w,u), Area(u,v));
                const float3 values = area * rcp(clipW);
                const float sum = values.x + values.y + values.z;
                const float magnitude = dot(abs(values), float3(1,1,1));
                if (abs(area.x + area.y + area.z) >= 0.5 && isfinite(sum) && isfinite(magnitude) &&
                    abs(sum) > max(1.e-30, 1.e-7 * magnitude))
                {
                    weights = values / sum;
                    return all(isfinite(weights));
                }
            }
#endif
            return Weights(a,b,c,NativeNDC(position),weights);
        }

        float2 InterpolateUV(Vertex a, Vertex b, Vertex c, float3 weights)
        {
            return a.uv + weights.y * (b.uv - a.uv) + weights.z * (c.uv - a.uv);
        }

        Attachments PSResolve(float4 position : SV_Position)
        {
            uint width, height;
            VisibilityIDs.GetDimensions(width, height);
            if (width != 2560u || height != 1440u || !all(isfinite(position.xy)) ||
                any(position.xy < 0.0) || any(position.xy >= float2(2560, 1440)))
                return Invalid(0u, -1.0);
            const uint2 pixel = uint2(position.xy);
            const uint packed = VisibilityIDs.Load(int3(pixel, 0));
#if RVX_VB_CORRECT
            const uint id = packed & 0x003fffffu;
            const uint code = packed>>22u;
            if (code > 730u || (id==0u && code!=0u)) return Invalid(id, -6.0);
            const uint correction = code>=729u ? 0u : code;
#else
            const uint id = packed;
            const uint correction = 0;
#endif
            if (id == 0u) return (Attachments)0;
            uint indexCount, vertexCount;
            if (!Layout(indexCount, vertexCount) || id > indexCount / 3u)
                return Invalid(id, -2.0);
            const uint first = (id - 1u) * 3u;
            Vertex a, b, c;
            if (!Fetch(first, vertexCount, a)) return Invalid(id, -3.0);
            if (!Fetch(first+1u, vertexCount, b)) return Invalid(id, -3.0);
            if (!Fetch(first+2u, vertexCount, c)) return Invalid(id, -3.0);
            if (a.material != b.material || a.material != c.material) return Invalid(id, -3.0);

            // Fine derivatives use right minus left and bottom minus top,
            // including at a silhouette where the partner has a different ID.
            const float sx = (pixel.x & 1u) ? -1.0 : 1.0;
            const float sy = (pixel.y & 1u) ? -1.0 : 1.0;
            float3 weights, horizontal, vertical;
            if (!AtPixel(a.clip, b.clip, c.clip, position.xy, correction, weights)) return Invalid(id, -4.0);
            if (!AtPixel(a.clip, b.clip, c.clip, position.xy + float2(sx, 0), correction, horizontal))
                return Invalid(id, -4.0);
            if (!AtPixel(a.clip, b.clip, c.clip, position.xy + float2(0, sy), correction, vertical))
                return Invalid(id, -4.0);
            const float2 uv = InterpolateUV(a, b, c, weights);
            const float2 dx = (InterpolateUV(a, b, c, horizontal) - uv) * sx;
            const float2 dy = (InterpolateUV(a, b, c, vertical) - uv) * sy;
            const float3 normal = weights.x * a.normal + weights.y * b.normal + weights.z * c.normal;
            const float4 clip = weights.x * a.clip + weights.y * b.clip + weights.z * c.clip;
            const float4 delta = weights.x * a.delta + weights.y * b.delta + weights.z * c.delta;
            return Surface(id, a.material, normal, uv, clip, delta, float4(dx, dy));
        }
    )";
}
