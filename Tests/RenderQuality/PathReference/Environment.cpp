#include "Environment.h"

#include "Resource/Cooked/CookedEnvironmentArtifact.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>
#include <numbers>
#include <stdexcept>

namespace RVX::Reference
{
    namespace
    {
        constexpr double UniformMix = 0.01;
        constexpr double SphereArea = 4.0 * std::numbers::pi;

        void CheckRadiance(Vec3 rgb)
        {
            for (float value : {rgb.x, rgb.y, rgb.z})
                if (!std::isfinite(value) || value < 0)
                    throw std::runtime_error("Invalid scene-linear environment radiance");
        }

        // HDRTextureLoader::GetCubemapDirection, with face coordinates in [-1,1].
        Vec3 FaceDirection(int face, float s, float t)
        {
            switch (face)
            {
            case 0: return {1, -t, -s};
            case 1: return {-1, -t, s};
            case 2: return {s, 1, t};
            case 3: return {s, -1, -t};
            case 4: return {s, -t, 1};
            default: return {-s, -t, -1};
            }
        }

        struct FaceUV
        {
            int face;
            float s;
            float t;
        };

        FaceUV Project(Vec3 d)
        {
            const auto a = glm::abs(d);
            if (!std::isfinite(a.x) || !std::isfinite(a.y) || !std::isfinite(a.z) ||
                std::max({a.x, a.y, a.z}) == 0)
                throw std::runtime_error("Invalid environment direction");
            if (a.x >= a.y && a.x >= a.z)
                return {d.x > 0 ? 0 : 1, -d.z / d.x, -d.y / a.x};
            if (a.y >= a.z)
                return {d.y > 0 ? 2 : 3, d.x / a.y, d.z / d.y};
            return {d.z > 0 ? 4 : 5, d.x / d.z, -d.y / a.z};
        }

        int Cell(float coord, int size)
        {
            return std::min(size - 1, static_cast<int>((double(coord) + 1) * 0.5 * size));
        }

        double SolidAngle(int x, int y, int size)
        {
            const auto area = [size](int i, int j)
            {
                const double s = 2.0 * i / size - 1;
                const double t = 2.0 * j / size - 1;
                return std::atan2(s * t, std::sqrt(1 + s * s + t * t));
            };
            return area(x + 1, y + 1) - area(x + 1, y) - area(x, y + 1) + area(x, y);
        }
    }

    Environment::Environment(Vec3 constant) : m_constant(constant)
    {
        CheckRadiance(constant);
    }

    Environment::Environment(const std::filesystem::path& package)
    {
        const auto path = package / "cooked/grey-white-room-environment-v1/Sky19-world.rva";
        std::ifstream input(path, std::ios::binary);
        if (!input)
            throw std::runtime_error("Cannot open environment " + path.string());
        const std::vector<uint8> bytes(std::istreambuf_iterator<char>(input), {});
        Resource::CookedEnvironmentArtifact artifact;
        std::string error;
        if (!Resource::DeserializeCookedEnvironmentArtifact(bytes, artifact, error))
            throw std::runtime_error("Invalid cooked environment: " + error);

        // The reader validates canonical roles, sizes, six layers and payload hashes.
        // CreateCubemapTextureWithMips packs mip-major, then face, row, column.
        const auto& sky = artifact.textures[static_cast<size_t>(Resource::CookedEnvironmentTextureRole::Environment)];
        if (sky.width != sky.height)
            throw std::runtime_error("Expected square environment faces");
        m_size = static_cast<int>(sky.width);
        m_texels.resize(size_t(6) * sky.width * sky.height);
        for (size_t i = 0; i < m_texels.size(); ++i)
        {
            const auto* p = sky.rgba16f.data() + 4 * i;
            const Vec2 rg = glm::unpackHalf2x16(uint32(p[0]) | (uint32(p[1]) << 16));
            const Vec2 ba = glm::unpackHalf2x16(uint32(p[2]) | (uint32(p[3]) << 16));
            if (!std::isfinite(ba.y))
                throw std::runtime_error("Invalid environment alpha");
            m_texels[i] = Vec3(rg, ba.x) * artifact.intensity;
            CheckRadiance(m_texels[i]);
        }
        BuildDistribution();
    }

    void Environment::BuildDistribution()
    {
        m_cdf.assign(m_texels.size() + 1, 0.0);
        for (size_t i = 0; i < m_texels.size(); ++i)
        {
            const Vec3 rgb = m_texels[i];
            const double luminance = 0.2126 * rgb.r + 0.7152 * rgb.g + 0.0722 * rgb.b;
            const int x = static_cast<int>(i % m_size);
            const int y = static_cast<int>((i / m_size) % m_size);
            m_cdf[i + 1] = m_cdf[i] + luminance * SolidAngle(x, y, m_size);
        }
        const double total = m_cdf.back();
        if (total == 0)
            m_cdf.clear();
        else
            for (double& p : m_cdf)
                p /= total;
    }

    Vec3 Environment::Texel(int face, int x, int y) const
    {
        if (x < 0 || y < 0 || x >= m_size || y >= m_size)
        {
            // Reproject out-of-face bilinear taps onto the neighboring face.
            const float step = 2.0f / static_cast<float>(m_size);
            const auto uv = Project(FaceDirection(face, (static_cast<float>(x) + 0.5f) * step - 1,
                                                       (static_cast<float>(y) + 0.5f) * step - 1));
            face = uv.face;
            x = Cell(uv.s, m_size);
            y = Cell(uv.t, m_size);
        }
        return m_texels[(size_t(face) * m_size + y) * m_size + x];
    }

    Vec3 Environment::Lookup(Vec3 direction) const
    {
        const auto [face, s, t] = Project(direction);
        if (!m_size)
            return m_constant;
        const float halfSize = 0.5f * static_cast<float>(m_size);
        const float px = (s + 1) * halfSize - 0.5f;
        const float py = (t + 1) * halfSize - 0.5f;
        const int x = static_cast<int>(std::floor(px));
        const int y = static_cast<int>(std::floor(py));
        const float u = px - static_cast<float>(x);
        const float v = py - static_cast<float>(y);
        return glm::mix(glm::mix(Texel(face, x, y), Texel(face, x + 1, y), u),
                        glm::mix(Texel(face, x, y + 1), Texel(face, x + 1, y + 1), u), v);
    }

    float Environment::Pdf(Vec3 direction) const
    {
        const auto [face, s, t] = Project(direction);
        if (m_cdf.empty())
            return static_cast<float>(1 / SphereArea);
        const size_t i = (size_t(face) * m_size + Cell(t, m_size)) * m_size + Cell(s, m_size);
        // Sample is uniform in face area inside the chosen texel.
        // dOmega = ds dt / (1+s^2+t^2)^(3/2).
        const double r2 = 1.0 + double(s) * s + double(t) * t;
        const double density = (m_cdf[i + 1] - m_cdf[i]) * 0.25 * m_size * m_size * r2 * std::sqrt(r2);
        return static_cast<float>(UniformMix / SphereArea + (1 - UniformMix) * density);
    }

    Vec3 Environment::Sample(float select, float u, float v) const
    {
        for (float r : {select, u, v})
            if (!(r >= 0 && r < 1))
                throw std::runtime_error("Expected environment samples in [0,1)");
        if (m_cdf.empty() || select < UniformMix)
        {
            const float y = 1 - 2 * u;
            const float radius = std::sqrt(std::max(0.0f, 1 - y * y));
            const float phi = 2 * std::numbers::pi_v<float> * v;
            return {radius * std::cos(phi), y, radius * std::sin(phi)};
        }
        const double p = (select - UniformMix) / (1 - UniformMix);
        const auto upper = std::upper_bound(m_cdf.begin(), m_cdf.end(), p);
        const size_t i = static_cast<size_t>(upper - m_cdf.begin() - 1);
        const int face = static_cast<int>(i / m_size / m_size);
        const float s = static_cast<float>(2 * (double(i % m_size) + u) / m_size - 1);
        const float t = static_cast<float>(2 * (double(i / m_size % m_size) + v) / m_size - 1);
        return glm::normalize(FaceDirection(face, s, t));
    }

    void TestEnvironment()
    {
        const auto require = [](bool ok)
        {
            if (!ok)
                throw std::runtime_error("Environment sampling self-test failed");
        };
        const Environment constant(Vec3(1, 2, 3));
        const Vec3 d = constant.Sample(0.2f, 0.75f, 0.5f);
        require(std::abs(glm::length(d) - 1) < 1e-6f && d.y == -0.5f);
        require(constant.Lookup(d) == Vec3(1, 2, 3) && std::abs(constant.Pdf(d) * SphereArea - 1) < 1e-6);

        Environment sky(Vec3(0));
        sky.m_size = 2;
        for (int i = 0; i < 24; ++i)
            sky.m_texels.emplace_back(static_cast<float>(i));
        sky.BuildDistribution();
        const Vec3 corners[] = {{2, 1, 1}, {-2, 1, -1}, {-1, 2, -1},
                                {-1, -2, 1}, {-1, 1, 2}, {1, 1, -2}};
        double integral = 0;
        for (int face = 0; face < 6; ++face)
        {
            const float base = static_cast<float>(4 * face);
            require(sky.Lookup(corners[face]) == Vec3(base));
            require(sky.Lookup(FaceDirection(face, 0, 0)) == Vec3(base + 1.5f));
            constexpr int N = 96;
            for (int y = 0; y < N; ++y)
                for (int x = 0; x < N; ++x)
                {
                    const float s = (2.0f * static_cast<float>(x) + 1) / N - 1;
                    const float t = (2.0f * static_cast<float>(y) + 1) / N - 1;
                    integral += sky.Pdf(FaceDirection(face, s, t)) * SolidAngle(x, y, N);
                }
        }
        require(std::abs(integral - 1) < 0.0002);
        require(std::abs(sky.Pdf(corners[0]) * SphereArea - UniformMix) < 1e-7);
        // Each of these 2x2 face texels subtends exactly the same solid angle.
        // Selecting their centers therefore yields a histogram proportional to i.
        constexpr int samples = 27600;
        std::array<int, 24> counts{};
        for (int i = 0; i < samples; ++i)
        {
            const float p = static_cast<float>(UniformMix + (1 - UniformMix) * (i + 0.5) / samples);
            const Vec3 w = sky.Sample(p, 0.5f, 0.5f);
            require(std::abs(glm::length(w) - 1) < 1e-6f);
            const int index = static_cast<int>(std::round(sky.Lookup(w).x));
            ++counts.at(static_cast<size_t>(index));
            const double expected = UniformMix / SphereArea + (1 - UniformMix) * index / 276 * std::sqrt(3.375);
            require(std::abs(sky.Pdf(w) - expected) < 1e-6);
        }
        for (int i = 0; i < 24; ++i)
            require(counts[i] == i * 100);
    }
}
