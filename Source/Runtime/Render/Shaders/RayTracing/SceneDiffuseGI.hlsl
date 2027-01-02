// Explicit wide scene material and light transport. Keep legacy layouts unchanged.
#define RVX_SCENE_GI 1
#if defined(__spirv__)
#define RVX_SCENE_GI_BANDS 1
#endif
#include "RayTracedDiffuseGI.hlsl"
