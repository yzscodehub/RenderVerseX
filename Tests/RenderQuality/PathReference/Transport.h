#pragma once

#include "Scene.h"

namespace RVX::Reference
{
    class Bvh;
    class Environment;

    struct Radiance
    {
        Vec3 background{};
        Vec3 direct{};
        Vec3 indirect{};
        Vec3 glossy{};
        Vec3 transmission{};
        uint32 segments = 0;

        Vec3 Total() const { return background + direct + indirect + glossy + transmission; }
    };

    struct Settings
    {
        uint32 depth = 8;
        bool sampleEnvironment = true;
        bool roulette = true;
        // Isotropic calibration fixture. The authored room has no added lights.
        Vec3 pointPosition{};
        float candela = 0;
    };

    struct Camera
    {
        Vec3 eye{}, forward{}, right{}, up{};
        float nearZ = 0;
        float farZ = 0;
        float tanHalfY = 0;

        Ray Primary(float px, float py, uint32 width, uint32 height) const;
    };

    struct Rng
    {
        explicit Rng(uint32 seed, uint32 pixel, uint32 sample);
        float Next();
        uint64 state = 0;
    };

    struct Surface
    {
        Vec3 point{}, normal{}, geometric{};
        Vec3 color{};
        uint32 mesh = 0;
        uint32 material = 0;
        float distance = 0;
    };

    bool FirstSurface(const Scene& scene, const Bvh& bvh, Ray ray, Surface& surface);
    Radiance Trace(const Scene& scene, const Bvh& bvh, const Environment& env,
                   const Settings& settings, Ray ray, Rng& rng);
    void TestTransport();
}
