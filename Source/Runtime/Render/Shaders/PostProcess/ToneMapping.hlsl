// =============================================================================
// ToneMapping.hlsl - Tone mapping and gamma correction
// =============================================================================

#include "../Include/FullscreenTriangle.hlsli"
#include "../Include/Exposure.hlsli"

// =============================================================================
// Constant Buffer
// =============================================================================

cbuffer ToneMappingConstants : register(b0, space0)
{
    float Gamma;
    float WhitePoint;
    uint OperatorType;  // 0=Reinhard, 1=ReinhardExt, 2=ACES, 3=Uncharted2, 4=Neutral, other=Pass-through
    uint OutputColorSpace; // 0=Linear, 1=sRGB
    float2 TextureSize;
    float2 InvTextureSize;
    // Byte 32: optional LMS gains in xyz, local exposure strength in w.
    // This final float4 preserves the 48-byte cbuffer and std140 layout.
    float4 ToneMappingPadding;
};

#define TONE_MAPPING_OUTPUT_LINEAR 0
#define TONE_MAPPING_OUTPUT_SRGB 1

// =============================================================================
// Textures and Samplers
// =============================================================================

Texture2D<float4> InputTexture : register(t1, space0);
SamplerState LinearSampler : register(s2, space0);
StructuredBuffer<RVXExposureState> ExposureState : register(t4, space0);

// =============================================================================
// Tone Mapping Operators
// =============================================================================

// Simple Reinhard
float3 Reinhard(float3 hdr)
{
    return hdr / (hdr + 1.0);
}

// Extended Reinhard with white point
float3 ReinhardExtended(float3 hdr, float whitePoint)
{
    float3 numerator = hdr * (1.0 + hdr / (whitePoint * whitePoint));
    return numerator / (hdr + 1.0);
}

// ACES Filmic (approximate)
float3 ACESFilmic(float3 x)
{
    float a = 2.51;
    float b = 0.03;
    float c = 2.43;
    float d = 0.59;
    float e = 0.14;
    return saturate((x * (a * x + b)) / (x * (c * x + d) + e));
}

// Uncharted 2 filmic curve
float3 Uncharted2Partial(float3 x)
{
    float A = 0.15;  // Shoulder strength
    float B = 0.50;  // Linear strength
    float C = 0.10;  // Linear angle
    float D = 0.20;  // Toe strength
    float E = 0.02;  // Toe numerator
    float F = 0.30;  // Toe denominator
    return ((x * (A * x + C * B) + D * E) / (x * (A * x + B) + D * F)) - E / F;
}

float3 Uncharted2(float3 hdr, float whitePoint)
{
    float3 curr = Uncharted2Partial(hdr * 2.0);
    float3 whiteScale = 1.0 / Uncharted2Partial(whitePoint);
    return curr * whiteScale;
}

// Neutral tonemapper
float3 NeutralTonemap(float3 x)
{
    float a = 0.2;
    float b = 0.29;
    float c = 0.24;
    float d = 0.272;
    float e = 0.02;
    float f = 0.3;
    float whiteLevel = 5.3;
    float whiteClip = 1.0;
    
    float3 toneMapped = ((x * (a * x + c * b) + d * e) / (x * (a * x + b) + d * f)) - e / f;
    float3 whiteScale = 1.0 / (((whiteLevel * (a * whiteLevel + c * b) + d * e) / 
                                (whiteLevel * (a * whiteLevel + b) + d * f)) - e / f);
    return toneMapped * whiteScale;
}

// =============================================================================
// Display Conversion
// =============================================================================

// RQ1 guardrail: for UNORM back buffers, this shader owns the single
// linear-to-display conversion. HDR/offscreen consumers can request linear output.
float3 ApplyDisplayConversion(float3 linearColor, float gamma, uint outputColorSpace)
{
    if (outputColorSpace == TONE_MAPPING_OUTPUT_LINEAR)
    {
        return linearColor;
    }

    return pow(linearColor, 1.0 / gamma);
}

// =============================================================================
// Vertex Shader (Fullscreen Triangle)
// =============================================================================

struct VSOutput
{
    float4 Position : SV_POSITION;
    float2 TexCoord : TEXCOORD0;
};

VSOutput VSMain(uint vertexID : SV_VertexID)
{
    VSOutput output;

    output.TexCoord = RVX_GetFullscreenTriangleTexCoord(vertexID);
    output.Position = RVX_GetFullscreenTrianglePosition(output.TexCoord);
    return output;
}

// =============================================================================
// Pixel Shader
// =============================================================================

// Bradford gains operate on exposed linear RGB, before the display curve.
// Zero gains preserve the original path without a matrix round trip.
float3 BalanceExposedColor(float3 rgb)
{
    const float3 gain = ToneMappingPadding.xyz;
    if (!all(gain > 0.0))
        return rgb;

    float3 lms = float3(
        dot(rgb, float3(0.42265804, 0.49135664, 0.02736450)),
        dot(rgb, float3(0.05569080, 0.96155621, 0.02318937)),
        dot(rgb, float3(0.02137924, 0.08764392, 0.98074343))) * gain;
    return max(float3(
        dot(lms, float3( 2.53844797, -1.29348257, -0.04024325)),
        dot(lms, float3(-0.14600037,  1.11662241, -0.02232852)),
        dot(lms, float3(-0.04228838, -0.07159007,  1.02250731))), 0.0);
}

float LocalLogEV(float3 rgb)
{
    return log2(max(dot(rgb, float3(0.2126, 0.7152, 0.0722)), 1.0e-6) / 0.18);
}

float3 ApplyLocalExposure(float2 uv, float exposureRatio, float strength)
{
    const int2 last = max(int2(TextureSize), int2(1, 1)) - 1;
    const int2 center = clamp(int2(uv * TextureSize), int2(0, 0), last);
    const float3 rgb = BalanceExposedColor(InputTexture.Load(int3(center, 0)).rgb * exposureRatio);
    const float centerEV = LocalLogEV(rgb);
    // The center has spatial weight 2*2 and unit range weight.
    float weightedEV = 4.0 * centerEV;
    float weightSum = 4.0;
    [unroll]
    for (int y = -1; y <= 1; ++y)
    {
        [unroll]
        for (int x = -1; x <= 1; ++x)
        {
            if (x == 0 && y == 0)
                continue;
            const int2 p = clamp(center + int2(x, y) * 16, int2(0, 0), last);
            const float3 tap = BalanceExposedColor(InputTexture.Load(int3(p, 0)).rgb * exposureRatio);
            const float ev = LocalLogEV(tap);
            const float spatial = (x == 0 || y == 0) ? 2.0 : 1.0;
            const float weight = spatial * exp2(-abs(ev - centerEV));
            weightedEV += weight * ev;
            weightSum += weight;
        }
    }
    const float adjustment = clamp(-0.25 * (weightedEV / weightSum), -1.5, 1.5);
    return rgb * exp2(strength * adjustment);
}

float4 PSMain(VSOutput input) : SV_TARGET
{
    // HDR was written with the prior producer scale. Convert it to the
    // candidate's physical exposure using only E/P; CPU never reads the EV.
    const RVXExposureState exposureState = ExposureState[0];
    const float exposureRatio = RVXExposureStateIsValid(exposureState)
        ? RVXExposureScale(exposureState) /
            RVXExposurePreExposure(exposureState)
        : 1.0;
    float3 hdr;
    const float strength = saturate(ToneMappingPadding.w);
    [branch]
    if (strength > 0.0)
    {
        hdr = ApplyLocalExposure(input.TexCoord, exposureRatio, strength);
    }
    else
    {
        hdr = InputTexture.Sample(LinearSampler, input.TexCoord).rgb;
        hdr *= exposureRatio;
        hdr = BalanceExposedColor(hdr);
    }
    
    // Apply tone mapping
    float3 ldr;
    switch (OperatorType)
    {
    case 0:  // Reinhard
        ldr = Reinhard(hdr);
        break;
    case 1:  // Reinhard Extended
        ldr = ReinhardExtended(hdr, WhitePoint);
        break;
    case 2:  // ACES
        ldr = ACESFilmic(hdr);
        break;
    case 3:  // Uncharted 2
        ldr = Uncharted2(hdr, WhitePoint);
        break;
    case 4:  // Neutral
        ldr = NeutralTonemap(hdr);
        break;
    default:  // Pass-through
        ldr = saturate(hdr);
        break;
    }
    
    // Single display conversion for the final display write; linear consumers opt out explicitly.
    float3 output = ApplyDisplayConversion(ldr, Gamma, OutputColorSpace);
    
    return float4(output, 1.0);
}
