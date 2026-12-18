#include "DX12SceneHiZ.h"

#include <algorithm>
#include <cstdio>

namespace
{
constexpr cue::dx12::SceneOccluderTriangle k_front{{{{-1.0f, -1.0f, 0.25f}, {1.0f, -1.0f, 0.25f},
                                                    {-1.0f, 1.0f, 0.25f}}}, 0};
}

/// @brief 完全遮蔽だけを採用し、背面・Near Clip・カメラ移動時の誤除外を防ぐ
int main()
{
    const auto identity = cue::math::float4x4::identity();
    cue::dx12::SceneHiZ grid(1280, 720);
    if (!grid.rasterize(k_front, identity))
    {
        std::fprintf(stderr, "No front-face depth was rasterized.\n");
        return 1;
    }
    grid.finish();
    if (!grid.occludes({-0.72, -0.69, 0.5}, {-0.6, -0.58, 0.65}, identity))
    {
        std::fprintf(stderr, "The covered bounds stayed visible.\n");
        return 2;
    }
    if (grid.occludes({-0.72, -0.69, 0.1}, {-0.6, -0.58, 0.2}, identity) ||
        grid.occludes({-0.2, -0.2, 0.5}, {0.25, 0.25, 0.6}, identity) ||
        grid.occludes({-0.72, -0.69, -0.1}, {-0.6, -0.58, 0.5}, identity))
    {
        std::fprintf(stderr, "A closer, partially covered, or clipped bounds was rejected.\n");
        return 3;
    }

    cue::dx12::SceneHiZ moved(1280, 720);
    auto back = k_front;
    std::swap(back.vertices[1], back.vertices[2]);
    if (moved.rasterize(back, identity))
    {
        std::fprintf(stderr, "A back face contributed depth.\n");
        return 4;
    }
    auto translated = identity;
    translated.values[3][0] = 1.1f;
    if (!moved.rasterize(k_front, translated))
    {
        std::fprintf(stderr, "The shifted front face did not render.\n");
        return 5;
    }
    moved.finish();
    if (moved.occludes({-0.72, -0.69, 0.5}, {-0.6, -0.58, 0.65}, identity))
    {
        std::fprintf(stderr, "The previous frame's occluder was reused.\n");
        return 6;
    }
    return 0;
}
