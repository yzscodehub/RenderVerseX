#ifndef RVX_MATERIAL_SAMPLERS_HLSLI
#define RVX_MATERIAL_SAMPLERS_HLSLI

// One sampler for each of the thirteen material textures.
SamplerState BaseColorSampler : register(s14, space2);
SamplerState NormalSampler : register(s15, space2);
SamplerState MetallicRoughnessSampler : register(s16, space2);
SamplerState OcclusionSampler : register(s17, space2);
SamplerState EmissiveSampler : register(s18, space2);
SamplerState ToonRampSampler : register(s19, space2);
SamplerState TransmissionSampler : register(s20, space2);
SamplerState ThicknessSampler : register(s21, space2);
SamplerState SpecularSampler : register(s22, space2);
SamplerState SpecularColorSampler : register(s23, space2);
SamplerState ClearcoatSampler : register(s24, space2);
SamplerState ClearcoatRoughnessSampler : register(s25, space2);
SamplerState ClearcoatNormalSampler : register(s26, space2);

#endif // RVX_MATERIAL_SAMPLERS_HLSLI
