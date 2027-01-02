#pragma once

#include "Scene.h"

namespace RVX::Reference
{
    void TestEnvironment();

    class Environment
    {
    public:
        explicit Environment(const std::filesystem::path& package);
        explicit Environment(Vec3 constant);

        Vec3 Lookup(Vec3 direction) const;
        float Pdf(Vec3 direction) const; // Per steradian, including the uniform mixture.
        Vec3 Sample(float select, float u, float v) const;

    private:
        friend void TestEnvironment();
        void BuildDistribution();
        Vec3 Texel(int face, int x, int y) const;

        int m_size = 0;
        Vec3 m_constant{};
        std::vector<Vec3> m_texels;
        std::vector<double> m_cdf;
    };
}
