// Read the same binary32 AABBs and planes as the two compute entry points.
#include "Render/Visibility/RenderVisibility.h"
#include <array>
#include <fstream>
#include <stdexcept>

namespace
{
    using namespace RVX;

    template <class T>
    T Read(std::istream& input)
    {
        T v{};
        if (!input.read(reinterpret_cast<char*>(&v), sizeof(v)))
            throw std::runtime_error("short input");
        return v;
    }

    Vec4 Vector(std::istream& input)
    {
        const auto a = Read<std::array<float, 4>>(input);
        return Vec4(a[0], a[1], a[2], a[3]);
    }
}

int main(int argc, char** argv)
{
    if (argc != 3)
        return 1;
    std::ifstream in(argv[1], std::ios::binary);
    std::ofstream out(argv[2], std::ios::binary);
    if (!in || !out)
        return 2;
    const auto batches = Read<uint32>(in);
    for (uint32 b = 0; b < batches; ++b)
    {
        RenderVisibilityFrustum f{};
        for (auto& plane : f.planes)
            plane = Vector(in);
        const uint32 flags = Read<uint32>(in);
        (void)Vector(in);
        const uint32 count = Read<uint32>(in);
        for (uint32 i = 0; i < count; ++i)
        {
            const Vec3 low(Vector(in));
            const Vec3 high(Vector(in));
            (void)Vector(in);
            (void)Read<uint32>(in);
            bool invalid = false;
            const bool keep = IsRenderVisibilityAABBVisible(AABB(low, high), f, &invalid);
            const uint32 result = ((keep || !(flags & 1)) ? 1u : 0u) | (invalid ? 2u : 0u);
            out.write(reinterpret_cast<const char*>(&result), sizeof(result));
        }
    }
    out.flush();
    return (in.peek() != std::char_traits<char>::eof() || !out) ? 3 : 0;
}
