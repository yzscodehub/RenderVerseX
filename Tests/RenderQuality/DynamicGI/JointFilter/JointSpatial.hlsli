Texture2D<float4> PointIrradiance : register(t6);
[[vk::image_format("rgba16f")]]
RWTexture2D<float4> PointOutput : register(u7);

[numthreads(8,8,1)]
void CSMain(uint3 id : SV_DispatchThreadID)
{
    if (any(id.xy >= ExtentAndStep.xy))
        return;
    const int3 pixel = int3(id.xy, 0);
    const float4 center = Irradiance.Load(pixel);
    const float4 pointCenter = PointIrradiance.Load(pixel);
    const bool filterEnvironment = !(center.a < 0.5);
    const bool filterPoint = !(pointCenter.a < 0.5);
    if (!filterEnvironment && !filterPoint)
    {
        Output[id.xy] = center;
        PointOutput[id.xy] = pointCenter;
        return;
    }

    const float3 normal = DecodeNormal(Normal.Load(pixel).xy);
    const float depth = LinearDepth(id.xy);
    float3 sum = 0;
    float3 pointSum = 0;
    float total = 0;
    float pointTotal = 0;
    for (int y = -2; y <= 2; ++y)
    {
        for (int x = -2; x <= 2; ++x)
        {
            const int2 p = clamp(int2(id.xy)+int2(x,y)*int(ExtentAndStep.z),int2(0,0),int2(ExtentAndStep.xy)-1);
            const int3 coord = int3(p, 0);
            const float4 value = Irradiance.Load(coord);
            const float4 pointValue = PointIrradiance.Load(coord);
            const bool useEnvironment = filterEnvironment && !(value.a < 0.5);
            const bool usePoint = filterPoint && !(pointValue.a < 0.5);
            if (!useEnvironment && !usePoint)
                continue;
            if (ExtentAndStep.w != 0 && MaterialIdentity.Load(coord) != MaterialIdentity.Load(pixel))
                continue;
            const float agreement = saturate(dot(normal, DecodeNormal(Normal.Load(coord).xy)));
            if (agreement < 0.9)
                continue;
            const float weight = exp(-0.5*float(x*x+y*y)/2.0)*pow(agreement,32.0)*
                exp(-abs(depth-LinearDepth(p))/max(0.002,depth*0.01));
            if (useEnvironment)
            {
                sum += value.rgb*weight;
                total += weight;
            }
            if (usePoint)
            {
                pointSum += pointValue.rgb*weight;
                pointTotal += weight;
            }
        }
    }
    Output[id.xy] = filterEnvironment ? float4(sum/max(total,1e-8),center.a) : center;
    PointOutput[id.xy] = filterPoint ? float4(pointSum/max(pointTotal,1e-8),pointCenter.a) : pointCenter;
}
