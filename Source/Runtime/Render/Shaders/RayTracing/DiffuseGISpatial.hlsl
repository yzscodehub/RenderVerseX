Texture2D<float4> Irradiance : register(t0);
Texture2D<float> Depth : register(t1);
Texture2D<float4> Normal : register(t2);
Texture2D<uint> MaterialIdentity : register(t5);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> Output : register(u3);
cbuffer Parameters : register(b4)
{
    float4 DepthProjection;
    uint4 ExtentAndStep;
};
float3 DecodeNormal(float2 encoded)
{
    float2 p=encoded*2-1;
    float3 n=float3(p,1-abs(p.x)-abs(p.y));
    if(n.z<0) n.xy=(1-abs(n.yx))*float2(n.x>=0?1:-1,n.y>=0?1:-1);
    return normalize(n);
}
float LinearDepth(uint2 p)
{
    float depth=Depth.Load(int3(p,0));
    float denominator=depth*DepthProjection.z-DepthProjection.x;
    return abs(denominator)>1e-8 ? abs((DepthProjection.y-depth*DepthProjection.w)/denominator) : 0;
}
[numthreads(8,8,1)]
void CSMain(uint3 id:SV_DispatchThreadID)
{
    if(any(id.xy>=ExtentAndStep.xy)) return;
    float4 center=Irradiance.Load(int3(id.xy,0));
    if(center.a<0.5) {Output[id.xy]=center;return;}
    float3 normal=DecodeNormal(Normal.Load(int3(id.xy,0)).xy);
    float depth=LinearDepth(id.xy);
    float3 sum=0; float total=0;
    for(int y=-2;y<=2;++y) for(int x=-2;x<=2;++x)
    {
        int2 p=clamp(int2(id.xy)+int2(x,y)*int(ExtentAndStep.z),int2(0,0),int2(ExtentAndStep.xy)-1);
        float4 value=Irradiance.Load(int3(p,0));
        if(value.a<0.5) continue;
        // Irradiance is material-independent, while materialized radiance
        // includes albedo and lobe response. Never spread it across materials.
        if(ExtentAndStep.w!=0 && MaterialIdentity.Load(int3(p,0))!=MaterialIdentity.Load(int3(id.xy,0))) continue;
        float agreement=saturate(dot(normal,DecodeNormal(Normal.Load(int3(p,0)).xy)));
        if(agreement<0.9) continue;
        float weight=exp(-0.5*float(x*x+y*y)/2.0)*pow(agreement,32.0)*
            exp(-abs(depth-LinearDepth(p))/max(0.002,depth*0.01));
        sum+=value.rgb*weight;total+=weight;
    }
    Output[id.xy]=float4(sum/max(total,1e-8),center.a);
}
