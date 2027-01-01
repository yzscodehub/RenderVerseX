// Counterfactual visibility for the fixed Hero sensor. No lighting estimator,
// screen-space buffers, stochastic directions or history enter this trace.
#include "../Bvh.h"
#include "../Transport.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <vector>

namespace RVX::Reference
{
    namespace
    {
        constexpr uint32 Width = 2560, Height = 1440;
        constexpr uint32 Thin = 1, Coat = 2, Interior = 4;
        struct CameraRecord
        {
            uint64 frame, tick;
            Mat4 vp, inverse;
            Vec4 eye;
            std::array<uint32, 4> extentSamplesSeed;
        };
        struct SurfaceRecord
        {
            uint32 mesh = ~0u, material = ~0u;
            float distance = 0, depth = 0;
            std::array<float, 3> normal{};
            uint32 flags = 0;
        };
        struct Pixel
        {
            SurfaceRecord primary, reflected;
        };
        static_assert(std::endian::native == std::endian::little);
        static_assert(sizeof(CameraRecord) == 176 && sizeof(Pixel) == 64);

        struct Sensor
        {
            glm::dmat4 vp, inverse;
            glm::dvec3 eye;

            explicit Sensor(const CameraRecord& camera)
                : vp(camera.vp), inverse(glm::inverse(vp)), eye(camera.eye)
            {
                if (camera.extentSamplesSeed[0] != Width || camera.extentSamplesSeed[1] != Height ||
                    !std::isfinite(glm::determinant(inverse)))
                    throw std::runtime_error("Invalid witness camera");
            }

            Ray Primary(uint32 x, uint32 y) const
            {
                // Solve from the actual jittered projection in double precision.
                // The near-plane inverse in float loses precision for this room.
                const glm::dvec4 ndc((x + .5)*2/Width - 1, 1 - (y + .5)*2/Height, 0, 1);
                const auto nearH = inverse * ndc;
                const auto farH = nearH + inverse[2];
                const auto nearPoint = glm::dvec3(nearH)/nearH.w;
                const auto farPoint = glm::dvec3(farH)/farH.w;
                return {Vec3(eye), Vec3(glm::normalize(farPoint - nearPoint)),
                        float(glm::distance(nearPoint, eye)), float(glm::distance(farPoint, eye))};
            }

            SurfaceRecord Describe(const Scene& scene, const Surface& hit) const
            {
                const auto& m = scene.materials[hit.material].params;
                const bool thin = m.transmission > 0 || m.alphaMode == MaterialSourceAlphaMode::Blend;
                const auto clip = vp * glm::dvec4(hit.point, 1);
                return {hit.mesh, hit.material, hit.distance, float(clip.z/clip.w),
                        {hit.normal.x, hit.normal.y, hit.normal.z},
                        (thin ? Thin : 0u) | (m.clearcoatFactor > 0 ? Coat : 0u)};
            }
        };

        Pixel TracePixel(const Scene& scene, const Bvh& bvh, const Sensor& sensor, uint32 x, uint32 y)
        {
            Pixel result;
            const auto ray = sensor.Primary(x, y);
            Surface receiver;
            if (!FirstSurface(scene, bvh, ray, receiver))
                return result;
            result.primary = sensor.Describe(scene, receiver);
            if (result.primary.flags & Thin)
                return result;
            // Avoid coverage edges. Neither neighboring color nor any GPU
            // pixel is consulted in this geometric support test.
            bool interior = true;
            for (const auto d : {IVec2(-1, 0), IVec2(1, 0), IVec2(0, -1), IVec2(0, 1)})
            {
                Surface neighbor;
                if (!FirstSurface(scene, bvh, sensor.Primary(uint32(int(x)+d.x), uint32(int(y)+d.y)), neighbor) ||
                    neighbor.mesh != receiver.mesh || neighbor.material != receiver.material ||
                    std::abs(neighbor.distance - receiver.distance) > .01f*receiver.distance)
                {
                    interior = false;
                    break;
                }
            }
            if (interior)
                result.primary.flags |= Interior;
            if (result.primary.flags & Coat)
            {
                const Vec3 direction = glm::normalize(glm::reflect(ray.direction, receiver.normal));
                Surface reflected;
                if (FirstSurface(scene, bvh, {receiver.point + .002f*receiver.normal, direction, .001f, 1000.f},
                                 reflected))
                {
                    result.reflected = sensor.Describe(scene, reflected);
                    // A secondary distance is measured from its own launch
                    // point. It has no camera device-depth interpretation.
                    result.reflected.depth = 0;
                }
            }
            return result;
        }

        void Render(const std::filesystem::path& package, const std::filesystem::path& cameras,
                    const std::filesystem::path& output)
        {
            std::array<CameraRecord, 4> records{};
            std::ifstream input(cameras, std::ios::binary);
            if (!input.read(reinterpret_cast<char*>(records.data()), sizeof(records)) ||
                input.peek() != std::char_traits<char>::eof())
                throw std::runtime_error("Expected four endpoint journal records");
            if (std::filesystem::exists(output))
                throw std::runtime_error("Witness destination exists");
            std::ofstream file(output, std::ios::binary);
            file.exceptions(std::ios::badbit | std::ios::failbit);
            Scene scene = LoadRoom(package);
            std::vector<Pixel> grid((Width/4)*(Height/4));
            for (uint32 state = 0; state < 2; ++state)
            {
                if (state)
                {
                    // The driver verifies the issued identity root and all
                    // seven direct children against the applied ECS event.
                    std::array<bool, 7> moved{};
                    for (auto& t : scene.triangles)
                    {
                        if (t.mesh < 58 || t.mesh > 64)
                            continue;
                        moved[t.mesh - 58] = true;
                        for (auto& v : t.v)
                            v.position.z += .8f;
                    }
                    if (!std::all_of(moved.begin(), moved.end(), [](bool b) { return b; }))
                        throw std::runtime_error("Incomplete table geometry");
                }
                const Bvh bvh(scene.triangles);
                for (uint32 i = 0; i < records.size(); ++i)
                {
                    if (records[i].tick != 116u+i || records[i].frame == 0)
                        throw std::runtime_error("Unexpected witness epoch");
                    const Sensor sensor(records[i]);
                    for (uint32 y = 2; y < Height; y += 4)
                        for (uint32 x = 2; x < Width; x += 4)
                            grid[(y/4)*(Width/4)+x/4] = TracePixel(scene, bvh, sensor, x, y);
                    file.write(reinterpret_cast<const char*>(grid.data()), std::streamsize(grid.size()*sizeof(Pixel)));
                }
            }
            file.close();
        }
    }
}

int main(int argc, char** argv)
{
    try
    {
        if (argc != 4)
            throw std::runtime_error("Expected Cooked package, camera records and witness output");
        RVX::Reference::Render(argv[1], argv[2], argv[3]);
        return 0;
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
