// Inside Capture::Collect, before the variable-length list of skip reasons.
// Count all retained lights, including lights outside the camera frustum.
size_t directional = 0, point = 0, spot = 0;
for (const auto& light : scene.GetLights())
{
    switch (light.type)
    {
        case RenderLight::Type::Directional: ++directional; break;
        case RenderLight::Type::Point: ++point; break;
        case RenderLight::Type::Spot: ++spot; break;
        default: throw std::runtime_error("Unknown scene light type");
    }
}
// Reasons may overlap. The original observer's policy count is the union.
size_t invalidSource = 0, textureExtensions = 0, shadingModel = 0;
for (const auto& material : records)
{
    invalidSource += material.sourceMaterialValid != 1;
    textureExtensions += (material.sourceTextureFlags & ~31u) != 0;
    shadingModel += material.shadingModel == 1 || material.shadingModel > 3;
}
row << ' ' << scene.GetLightCount() << ' ' << directional << ' ' << point << ' ' << spot
    << ' ' << invalidSource << ' ' << textureExtensions << ' ' << shadingModel;
