#include "DiffuseGIComposite.hlsli"
Texture2D<float4> Scene : register(t0);
Texture2D<float4> DiffuseBaseline : register(t1);
Texture2D<float4> DiffuseResponse : register(t2);
Texture2D<float4> FilteredIrradiance : register(t3);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Output : register(u4);
RWByteAddressBuffer Diagnostics : register(u5);
SamplerState LinearClamp : register(s6);
cbuffer CompositeParameters : register(b7) { float4 RasterOffsetAndInvExtent; uint4 DiagnosticView; };
Texture2D<float4> SelectedSpecular : register(t8);

[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    uint width,height; Output.GetDimensions(width,height);
    if(id.x>=width || id.y>=height) return;
    float4 scene=Scene.Load(int3(id.xy,0));
    float4 baseline=DiffuseBaseline.Load(int3(id.xy,0));
    float4 response=DiffuseResponse.Load(int3(id.xy,0));
    if(response.a<0.5) { Output[id.xy]=DiagnosticView.x==0 ? scene : 0; return; }
    // The dedicated temporal history is unjittered; compose onto the current
    // jittered opaque surface before the presentation TAA removes jitter.
    float2 historyUV=(float2(id.xy)+0.5-RasterOffsetAndInvExtent.xy)*RasterOffsetAndInvExtent.zw;
    float4 irradiance=(DiagnosticView.x==1 || DiagnosticView.x==2)
        ? FilteredIrradiance.Load(int3(id.xy,0))
        : FilteredIrradiance.SampleLevel(LinearClamp,historyUV,0);
    // Irradiance history is already in the current pre-exposure domain.
    // Subtract the raster diffuse+AO+ambient floor exactly once. Specular,
    // direct lighting and emissive remain in the scene residual.
    bool valid=all(isfinite(scene)) && all(isfinite(baseline)) &&
        all(isfinite(response)) && all(isfinite(irradiance)) &&
        all(baseline.rgb>=0) && all(baseline.rgb<=scene.rgb) &&
        all(response.rgb>=0) && all(response.rgb<=1) && all(irradiance.rgb>=0);
    float3 materialized=0;
    if(DiagnosticView.y!=0)
        valid=valid && RVX_TryReplaceMaterializedIndirect(scene.rgb,baseline.rgb,
            SelectedSpecular.Load(int3(id.xy,0)).rgb,irradiance.rgb,materialized);
    if(!valid)
    {
        Diagnostics.InterlockedAdd(4,1);
        Diagnostics.InterlockedOr(16,256);
        uint ignored; Diagnostics.InterlockedCompareExchange(20,0,1u+id.x+(id.y<<16),ignored);
    }
    float3 diffuse=response.rgb*irradiance.rgb/3.14159265358979323846;
    float3 color=scene.rgb-baseline.rgb+diffuse;
    if(DiagnosticView.y!=0) color=materialized;
    if(DiagnosticView.x>=1 && DiagnosticView.x<=3) color=diffuse;
    else if(DiagnosticView.x==4) color=baseline.rgb;
    else if(DiagnosticView.x==5) color=SelectedSpecular.Load(int3(id.xy,0)).rgb;
    else if(DiagnosticView.x==6) color=scene.rgb-baseline.rgb;
    Output[id.xy]=valid ? float4(color,scene.a) : float4(0,0,0,0);
}
