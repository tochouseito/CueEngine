#include <Math/Curves.h>
#include <Math/Vector3.h>

#include <array>
#include <cstddef>

/// @brief 曲線の端点・接線と曲面の U / V 順序および中心を検証する
int main()
{
    using namespace cue::math;
    static_assert(hermite(1.0, 2.0, 3.0, -2.0, 0.0) == 1.0);
    static_assert(hermite(1.0, 2.0, 3.0, -2.0, 0.5) == 2.5);
    static_assert(hermite(1.0, 2.0, 3.0, -2.0, 1.0) == 3.0);
    static_assert(hermite_derivative(1.0, 2.0, 3.0, -2.0, 0.0) == 2.0);
    static_assert(hermite_derivative(1.0, 2.0, 3.0, -2.0, 1.0) == -2.0);
    const float3 start{};
    const float3 end{4, 8, 12};
    if (hermite(start, end, end, end, 0.5f) != float3{2, 4, 6} ||
        hermite_derivative(start, end, end, end, 0.5f) != end)
    {
        return 1;
    }
    const std::array points{0.0f, 1.0f, 1.0f, 0.0f};
    if (cubic_bezier(points, 0.0f) != 0.0f || cubic_bezier(points, 0.5f) != 0.75f ||
        cubic_bezier(points, 1.0f) != 0.0f)
    {
        return 2;
    }
    std::array<std::array<float3, 4>, 4> patch{};
    for (std::size_t v = 0; v < 4; ++v)
    {
        for (std::size_t u = 0; u < 4; ++u)
        {
            patch[v][u] = {static_cast<float>(u), points[u] + points[v], static_cast<float>(v)};
        }
    }
    if (bicubic_bezier(patch, 0.0f, 1.0f) != patch[3][0] || bicubic_bezier(patch, 1.0f, 0.0f) != patch[0][3] ||
        bicubic_bezier(patch, 0.5f, 0.5f) != float3{1.5f, 1.5f, 1.5f})
    {
        return 3;
    }
    return 0;
}
