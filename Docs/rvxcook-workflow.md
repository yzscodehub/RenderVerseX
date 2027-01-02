# Asset cooking

[Command line and profile parser](../Source/Programs/RVXCook/Private/CookMain.cpp)
· [CLI tests](../Tests/RenderHonestyValidation/main.cpp)
· [Runtime readers](../Source/Runtime/ResourceRuntime/Include/Resource/Cooked/)

## Example

```powershell
build\win_x64_debug\Source\Programs\RVXCook\Debug\RVXCook.exe `
  --source Assets\Source `
  --output build\Cooked `
  --manifest build\Cooked\CookManifest.rvxmanifest `
  --profile Assets\CookProfile.rvxprofile `
  --rewrite-gltf-texture-uris `
  --fail-on-errors
```

Example `CookProfile.rvxprofile`

```ini
RVX_COOK_PROFILE_V1
texture.compression=none
texture.compression[Textures/BaseColor_*.tga]=bc7
texture.compression[Textures/*_Normal.tga]=bc5
texture.compression[Textures/Foliage*.tga]=bc3
texture.compression[Textures/AO.tga]=bc1
mesh.generateTangents=true
mesh.optimizeMesh=false
mesh.generateLODs=true
mesh.lodCount=2
mesh.lodReductionFactor=0.5
environment.quality=high
```

A low-resolution environment bake loses detail that a higher runtime setting
cannot recover. Evaluate mesh LOD quality on the actual model.

## Experimental geometry

[Cluster preview](../Tests/RenderQuality/GorgeGeometry/LiveClusters/preview.py) · [Archive](../Source/Runtime/ResourceRuntime/Include/Resource/Cooked/VirtualGeometryPages.h)
· [Cache](../Source/Runtime/ResourceRuntime/Include/Resource/Cooked/VirtualGeometryPageCache.h)

The archive needs immutable storage for its lifetime. The cache borrows a span
until its next acquisition. A memory budget also needs room for the directory,
temporary decode buffers and any consumer copies.
