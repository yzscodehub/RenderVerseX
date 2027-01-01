// Direct per-draw pixel variants only. The existing direct vertex shaders
// supply the authored tangent frame and the no-table slot sentinel.
#if defined(RVX_GPU_SCENE_RASTER)
#error Material transport requires the direct per-draw layout
#endif
#define RVX_MATERIAL_TRANSPORT_V3 1
#include "DefaultLit.hlsl"
